#include "encoder/VideoEncoder.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include <d3d11_1.h>

#include "utils/Logger.h"
#include "utils/Text.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
}

namespace {

using Microsoft::WRL::ComPtr;

// Limite das caches de views: se a captura recriar muitas texturas (resizes seguidos), recomeça do zero.
constexpr size_t kMaxCachedViews = 32;

std::string errorText(int code) {
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, buffer, sizeof(buffer));
    return buffer;
}

bool isHardware(VideoEncoder::Backend backend) {
    return backend == VideoEncoder::Backend::Nvenc || backend == VideoEncoder::Backend::Amf ||
           backend == VideoEncoder::Backend::MediaFoundationHw;
}

const char* codecName(VideoEncoder::Backend backend) {
    switch (backend) {
        case VideoEncoder::Backend::Nvenc: return "h264_nvenc";
        case VideoEncoder::Backend::Amf: return "h264_amf";
        case VideoEncoder::Backend::MediaFoundationHw:
        case VideoEncoder::Backend::MediaFoundationSw: return "h264_mf";
        default: return "";
    }
}

// Ordem de tentativa. QLIP_ENCODER força um só (testes): nvenc, amf, mf ou mfsw.
std::vector<VideoEncoder::Backend> backendOrder() {
    using B = VideoEncoder::Backend;
    char* forced = nullptr;
    size_t length = 0;
    std::string value;
    if (_dupenv_s(&forced, &length, "QLIP_ENCODER") == 0 && forced) {
        value = forced;
        free(forced);
    }
    if (value == "nvenc") return {B::Nvenc};
    if (value == "amf") return {B::Amf};
    if (value == "mf") return {B::MediaFoundationHw};
    if (value == "mfsw") return {B::MediaFoundationSw};
    return {B::Nvenc, B::Amf, B::MediaFoundationHw, B::MediaFoundationSw};
}

// SPS e PPS (com os start codes) de um pacote Annex B: extradata para encoders que não a entregam no init.
std::vector<uint8_t> extractParameterSets(const uint8_t* data, int size) {
    std::vector<uint8_t> out;
    auto startCode = [&](int i) -> int {
        if (i + 3 <= size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) return 3;
        if (i + 4 <= size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) return 4;
        return 0;
    };
    int i = 0;
    while (i < size) {
        const int code = startCode(i);
        if (!code) {
            ++i;
            continue;
        }
        int end = i + code;
        while (end < size && !startCode(end)) ++end;
        if (i + code < size) {
            const int type = data[i + code] & 0x1F;
            if (type == 7 || type == 8) out.insert(out.end(), data + i, data + end);
        }
        i = end;
    }
    return out;
}

// RGB da tela (faixa completa) -> YUV BT.709 com faixa limitada, em inteiros (coeficientes * 256).
inline uint8_t lumaOf(int r, int g, int b) {
    return static_cast<uint8_t>(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
}
inline uint8_t clampByte(int v) {
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

}  // namespace

const wchar_t* VideoEncoder::backendName(Backend backend) {
    switch (backend) {
        case Backend::Nvenc: return L"NVENC (NVIDIA)";
        case Backend::Amf: return L"AMF (AMD)";
        case Backend::MediaFoundationHw: return L"Media Foundation (hardware)";
        case Backend::MediaFoundationSw: return L"Media Foundation (software, CPU)";
        default: return L"nenhum";
    }
}

VideoEncoder::~VideoEncoder() {
    close();
}

bool VideoEncoder::open(const Config& config, ID3D11Device* device, std::string* error) {
    close();
    config_ = config;
    width_ = config.width;
    height_ = config.height;

    if (!device) {
        if (error) *error = "Dispositivo de vídeo indisponível.";
        return false;
    }
    device_ = device;
    device_->GetImmediateContext(&context_);
    // Processador de vídeo do D3D11: opcional. Sem ele (adaptador básico), só o encoder de software, com conversão na CPU.
    if (FAILED(device_.As(&videoDevice_)) || FAILED(context_.As(&videoContext_))) {
        videoDevice_.Reset();
        videoContext_.Reset();
    }
    useProcessor_ = processorSupported();
    if (!useProcessor_) QLOG_WARN(L"Processador de vídeo do D3D11 indisponível: conversão de cor na CPU.");

    std::string failures;
    for (const Backend backend : backendOrder()) {
        if (isHardware(backend) && !useProcessor_) continue;  // os encoders de hardware recebem textura NV12 da GPU

        std::string backendError;
        std::vector<uint8_t> extradata;
        // Abre, codifica um frame de teste e reabre limpo: só assim se sabe que o encoder funciona neste PC
        // (o Media Foundation, por exemplo, só falha ao receber o primeiro frame).
        bool ok = openBackend(backend, &backendError) && probe(&extradata, &backendError);
        closeCodec();
        ok = ok && openBackend(backend, &backendError);
        if (!ok) {
            closeCodec();
            const std::string name = toUtf8(backendName(backend));
            QLOG_INFO(L"Encoder " + fromUtf8(name) + L" indisponível: " + fromUtf8(backendError));
            if (!failures.empty()) failures += "; ";
            failures += name + ": " + backendError;
            continue;
        }

        // Encoders que só põem SPS/PPS no primeiro keyframe: usa os do frame de teste (mesma configuração).
        if (codec_->extradata_size <= 0 && !extradata.empty()) {
            codec_->extradata = static_cast<uint8_t*>(av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (codec_->extradata) {
                std::memcpy(codec_->extradata, extradata.data(), extradata.size());
                codec_->extradata_size = static_cast<int>(extradata.size());
            }
        }
        backend_ = backend;
        QLOG_INFO(std::wstring(L"Encoder de vídeo: ") + backendName(backend) + L", " + std::to_wstring(width_) + L"x" +
                  std::to_wstring(height_) + L" a " + std::to_wstring(config.fps) + L" fps");
        return true;
    }

    if (error) *error = "Nenhum encoder de vídeo funcionou neste PC (" + failures + ").";
    close();
    return false;
}

bool VideoEncoder::processorSupported() {
    if (!videoDevice_ || !videoContext_) return false;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = desc.OutputWidth = static_cast<UINT>(width_);
    desc.InputHeight = desc.OutputHeight = static_cast<UINT>(height_);
    desc.InputFrameRate = DXGI_RATIONAL{static_cast<UINT>(config_.fps), 1};
    desc.OutputFrameRate = desc.InputFrameRate;
    desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    if (FAILED(videoDevice_->CreateVideoProcessorEnumerator(&desc, &enumerator))) return false;
    UINT support = 0;
    if (FAILED(enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &support)) ||
        !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) {
        return false;
    }
    if (FAILED(enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &support)) ||
        !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
        return false;
    }
    return true;
}

bool VideoEncoder::ensureHwFrames(std::string* error) {
    if (hwFrames_) return true;
    if (hwDevice_) av_buffer_unref(&hwDevice_);  // sobra de uma tentativa anterior que falhou nos frames

    // Dispositivo e frames D3D11 do FFmpeg sobre o mesmo dispositivo da captura: o encoder lê as texturas direto.
    hwDevice_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hwDevice_) {
        *error = "falha ao criar o contexto de vídeo da GPU";
        return false;
    }
    auto* deviceContext = reinterpret_cast<AVHWDeviceContext*>(hwDevice_->data);
    auto* d3dDevice = static_cast<AVD3D11VADeviceContext*>(deviceContext->hwctx);
    d3dDevice->device = device_.Get();
    device_->AddRef();  // o FFmpeg libera a referência dele ao destruir o contexto
    int result = av_hwdevice_ctx_init(hwDevice_);
    if (result < 0) {
        *error = "falha ao iniciar o contexto de vídeo da GPU (" + errorText(result) + ")";
        av_buffer_unref(&hwDevice_);
        return false;
    }

    hwFrames_ = av_hwframe_ctx_alloc(hwDevice_);
    if (!hwFrames_) {
        *error = "falha ao criar os buffers de vídeo da GPU";
        return false;
    }
    auto* frames = reinterpret_cast<AVHWFramesContext*>(hwFrames_->data);
    frames->format = AV_PIX_FMT_D3D11;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = width_;
    frames->height = height_;
    // Pool dinâmico (texturas avulsas, reaproveitadas): array de NV12 com render target não é aceito pelos drivers.
    // Ficam vivas só as texturas em voo (a convertida agora e as que o encoder ainda codifica).
    frames->initial_pool_size = 0;
    // Render target: saída do processador de vídeo (conversão BGRA -> NV12).
    static_cast<AVD3D11VAFramesContext*>(frames->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
    result = av_hwframe_ctx_init(hwFrames_);
    if (result < 0) {
        *error = "memória de GPU insuficiente para os buffers de vídeo (" + errorText(result) + ")";
        av_buffer_unref(&hwFrames_);
        return false;
    }
    return true;
}

bool VideoEncoder::openBackend(Backend backend, std::string* error) {
    const AVCodec* codec = avcodec_find_encoder_by_name(codecName(backend));
    if (!codec) {
        *error = std::string("o FFmpeg usado não tem o ") + codecName(backend);
        return false;
    }
    const bool hardware = isHardware(backend);
    if (hardware && !ensureHwFrames(error)) return false;

    codec_ = avcodec_alloc_context3(codec);
    if (!codec_) {
        *error = "falha ao criar o contexto do encoder";
        return false;
    }

    codec_->width = width_;
    codec_->height = height_;
    if (hardware) {
        codec_->pix_fmt = AV_PIX_FMT_D3D11;
        codec_->hw_frames_ctx = av_buffer_ref(hwFrames_);
        if (!codec_->hw_frames_ctx) {
            *error = "memória insuficiente para o encoder";
            return false;
        }
    } else {
        codec_->pix_fmt = AV_PIX_FMT_NV12;
    }
    codec_->time_base = AVRational{1, 1000000};  // timestamps em microssegundos
    codec_->framerate = AVRational{config_.fps, 1};
    codec_->bit_rate = static_cast<int64_t>(config_.bitrateKbps) * 1000;
    codec_->rc_max_rate = codec_->bit_rate;
    codec_->rc_buffer_size = static_cast<int>(codec_->bit_rate);
    codec_->gop_size = config_.fps;  // keyframe a cada 1 s: base para o replay cortar em keyframe
    codec_->max_b_frames = 0;        // sem B-frames: menor latência e uso de GPU
    // A conversão de cor gera BT.709 com faixa limitada: o arquivo declara isso, e os players mostram as cores certas.
    codec_->color_range = AVCOL_RANGE_MPEG;
    codec_->colorspace = AVCOL_SPC_BT709;
    codec_->color_primaries = AVCOL_PRI_BT709;
    codec_->color_trc = AVCOL_TRC_BT709;
    // Cabeçalhos SPS/PPS no contexto: o muxer MP4 precisa deles.
    codec_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    void* options = codec_->priv_data;
    switch (backend) {
        case Backend::Nvenc:
            // p2 + ll: encoder rápido, com baixa latência e pouco impacto no jogo.
            av_opt_set(options, "preset", "p2", 0);
            av_opt_set(options, "tune", "ll", 0);
            av_opt_set(options, "rc", "vbr", 0);
            // Keyframe pedido = IDR de verdade: é onde o replay e as gravações podem começar.
            av_opt_set_int(options, "forced-idr", 1, 0);
            break;
        case Backend::Amf:
            av_opt_set(options, "usage", "lowlatency", 0);
            av_opt_set(options, "quality", "speed", 0);
            av_opt_set(options, "rc", "vbr_peak", 0);
            av_opt_set_int(options, "forced_idr", 1, 0);
            break;
        case Backend::MediaFoundationHw:
        case Backend::MediaFoundationSw:
            av_opt_set_int(options, "hw_encoding", backend == Backend::MediaFoundationHw ? 1 : 0, 0);
            av_opt_set(options, "rate_control", "pc_vbr", 0);
            // Sem isso o Media Foundation usa o perfil Baseline (sem CABAC): imagem pior no mesmo bitrate.
            codec_->profile = AV_PROFILE_H264_HIGH;
            break;
        default:
            break;
    }

    const int result = avcodec_open2(codec_, codec, nullptr);
    if (result < 0) {
        *error = "não abriu (" + errorText(result) + ")";
        return false;
    }

    frame_ = av_frame_alloc();
    if (!frame_) {
        *error = "memória insuficiente para o frame de vídeo";
        return false;
    }
    if (!hardware) {
        frame_->format = AV_PIX_FMT_NV12;
        frame_->width = width_;
        frame_->height = height_;
        if (av_frame_get_buffer(frame_, 0) < 0) {
            *error = "memória insuficiente para o frame de vídeo";
            return false;
        }
    }
    hasKeyframe_ = false;
    keyframeRequested_ = false;
    return true;
}

bool VideoEncoder::probe(std::vector<uint8_t>* extradata, std::string* error) {
    // Frame de teste (conteúdo indiferente), depois flush: o encoder precisa devolver ao menos um pacote.
    AVFrame* test = av_frame_alloc();
    if (!test) {
        *error = "memória insuficiente";
        return false;
    }
    int result = 0;
    if (codec_->pix_fmt == AV_PIX_FMT_D3D11) {
        result = av_hwframe_get_buffer(hwFrames_, test, 0);
    } else {
        test->format = AV_PIX_FMT_NV12;
        test->width = width_;
        test->height = height_;
        result = av_frame_get_buffer(test, 0);
        if (result >= 0) {
            for (int y = 0; y < height_; ++y) std::memset(test->data[0] + y * test->linesize[0], 16, width_);
            for (int y = 0; y < height_ / 2; ++y) std::memset(test->data[1] + y * test->linesize[1], 128, width_);
        }
    }
    if (result < 0) {
        av_frame_free(&test);
        *error = "sem buffer para o frame de teste (" + errorText(result) + ")";
        return false;
    }
    test->pts = 0;
    test->pict_type = AV_PICTURE_TYPE_I;
    result = avcodec_send_frame(codec_, test);
    av_frame_free(&test);
    if (result < 0) {
        *error = "recusou o frame de teste (" + errorText(result) + ")";
        return false;
    }

    AVPacket* packet = av_packet_alloc();
    if (!packet) {
        *error = "memória insuficiente";
        return false;
    }
    bool gotPacket = false;
    bool flushed = false;
    // O flush só é aceito depois que o encoder pegar o frame de teste (receive_packet devolve EAGAIN).
    for (int guard = 0; guard < 1000; ++guard) {
        result = avcodec_receive_packet(codec_, packet);
        if (result == AVERROR(EAGAIN) && !flushed) {
            const int flushResult = avcodec_send_frame(codec_, nullptr);
            if (flushResult < 0 && flushResult != AVERROR(EAGAIN)) {
                result = flushResult;
                break;
            }
            flushed = flushResult >= 0;
            continue;
        }
        if (result < 0) break;
        gotPacket = true;
        if (extradata->empty() && (packet->flags & AV_PKT_FLAG_KEY)) {
            *extradata = extractParameterSets(packet->data, packet->size);
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    if (result != AVERROR_EOF) {
        *error = "falhou ao codificar o frame de teste (" + errorText(result) + ")";
        return false;
    }
    if (!gotPacket) {
        *error = "não devolveu nenhum pacote no teste";
        return false;
    }
    return true;
}

void VideoEncoder::closeCodec() {
    if (frame_) av_frame_free(&frame_);
    staged_ = Staged::None;
    if (codec_) avcodec_free_context(&codec_);
}

void VideoEncoder::close() {
    closeCodec();
    backend_ = Backend::None;
    inputViews_.clear();
    outputViews_.clear();
    processor_.Reset();
    enumerator_.Reset();
    processorSrcWidth_ = 0;
    processorSrcHeight_ = 0;
    gpuNv12_.Reset();
    stagingNv12_.Reset();
    stagingBgra_.Reset();
    if (hwFrames_) av_buffer_unref(&hwFrames_);
    if (hwDevice_) av_buffer_unref(&hwDevice_);
    videoContext_.Reset();
    videoDevice_.Reset();
    context_.Reset();
    device_.Reset();
}

bool VideoEncoder::ensureProcessor(int srcWidth, int srcHeight) {
    if (processor_ && processorSrcWidth_ == srcWidth && processorSrcHeight_ == srcHeight) return true;

    // Origem mudou de tamanho (troca de resolução, janela redimensionada): as views são do processador antigo.
    inputViews_.clear();
    outputViews_.clear();
    processor_.Reset();
    enumerator_.Reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = static_cast<UINT>(srcWidth);
    desc.InputHeight = static_cast<UINT>(srcHeight);
    desc.OutputWidth = static_cast<UINT>(width_);
    desc.OutputHeight = static_cast<UINT>(height_);
    desc.InputFrameRate = DXGI_RATIONAL{static_cast<UINT>(config_.fps), 1};
    desc.OutputFrameRate = desc.InputFrameRate;
    desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    if (FAILED(videoDevice_->CreateVideoProcessorEnumerator(&desc, &enumerator_))) return false;

    UINT support = 0;
    if (FAILED(enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &support)) ||
        !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) {
        return false;
    }
    if (FAILED(enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &support)) ||
        !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
        return false;
    }
    if (FAILED(videoDevice_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_))) return false;

    ID3D11VideoProcessor* processor = processor_.Get();
    videoContext_->VideoProcessorSetStreamFrameFormat(processor, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    // Sem "melhorias" automáticas do driver (nitidez, redução de ruído): a imagem sai como foi capturada.
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(processor, 0, FALSE);
    const RECT source{0, 0, srcWidth, srcHeight};
    const RECT target{0, 0, width_, height_};
    videoContext_->VideoProcessorSetStreamSourceRect(processor, 0, TRUE, &source);
    videoContext_->VideoProcessorSetStreamDestRect(processor, 0, TRUE, &target);
    videoContext_->VideoProcessorSetOutputTargetRect(processor, TRUE, &target);

    // RGB da tela (faixa completa) -> YUV BT.709 com faixa limitada (o padrão dos players para vídeo HD).
    ComPtr<ID3D11VideoContext1> videoContext1;
    if (SUCCEEDED(videoContext_.As(&videoContext1))) {
        videoContext1->VideoProcessorSetStreamColorSpace1(processor, 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        videoContext1->VideoProcessorSetOutputColorSpace1(processor, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE input{};
        input.RGB_Range = 0;      // 0-255
        input.YCbCr_Matrix = 1;   // BT.709
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE output{};
        output.YCbCr_Matrix = 1;
        output.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext_->VideoProcessorSetStreamColorSpace(processor, 0, &input);
        videoContext_->VideoProcessorSetOutputColorSpace(processor, &output);
    }

    processorSrcWidth_ = srcWidth;
    processorSrcHeight_ = srcHeight;
    return true;
}

ID3D11VideoProcessorOutputView* VideoEncoder::outputView(ID3D11Texture2D* texture, UINT arraySlice) {
    // Chave: textura + fatia. A view segura a textura, então o ponteiro não é reaproveitado enquanto está na cache.
    const UINT key = arraySlice;
    auto found = outputViews_.find(key);
    if (found != outputViews_.end()) {
        ComPtr<ID3D11Resource> resource;
        found->second->GetResource(&resource);
        if (resource.Get() == static_cast<ID3D11Resource*>(texture)) return found->second.Get();
        outputViews_.erase(found);
    }
    if (outputViews_.size() >= kMaxCachedViews) outputViews_.clear();

    D3D11_TEXTURE2D_DESC textureDesc{};
    texture->GetDesc(&textureDesc);
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc{};
    if (textureDesc.ArraySize > 1) {
        desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray.MipSlice = 0;
        desc.Texture2DArray.FirstArraySlice = arraySlice;
        desc.Texture2DArray.ArraySize = 1;
    } else {
        desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        desc.Texture2D.MipSlice = 0;
    }
    ComPtr<ID3D11VideoProcessorOutputView> view;
    if (FAILED(videoDevice_->CreateVideoProcessorOutputView(texture, enumerator_.Get(), &desc, &view))) return nullptr;
    outputViews_[key] = view;
    return view.Get();
}

bool VideoEncoder::blt(ID3D11Texture2D* bgra, ID3D11Texture2D* target, UINT slice) {
    ID3D11VideoProcessorInputView* input = nullptr;
    for (const InputView& cached : inputViews_) {
        if (cached.texture.Get() == bgra) input = cached.view.Get();
    }
    if (!input) {
        if (inputViews_.size() >= kMaxCachedViews) inputViews_.clear();
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
        desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        desc.Texture2D.MipSlice = 0;
        InputView created;
        created.texture = bgra;
        if (FAILED(videoDevice_->CreateVideoProcessorInputView(bgra, enumerator_.Get(), &desc, &created.view))) return false;
        input = created.view.Get();
        inputViews_.push_back(std::move(created));
    }

    ID3D11VideoProcessorOutputView* output = outputView(target, slice);
    if (!output) return false;

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input;
    return SUCCEEDED(videoContext_->VideoProcessorBlt(processor_.Get(), output, 0, 1, &stream));
}

bool VideoEncoder::ensureTexture(ComPtr<ID3D11Texture2D>& texture, DXGI_FORMAT format, int width, int height,
                                 bool staging) {
    if (texture) {
        D3D11_TEXTURE2D_DESC current{};
        texture->GetDesc(&current);
        if (current.Width == static_cast<UINT>(width) && current.Height == static_cast<UINT>(height)) return true;
        texture.Reset();
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    if (staging) {
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    } else {
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    }
    return SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &texture));
}

bool VideoEncoder::convert(ID3D11Texture2D* bgra, int srcWidth, int srcHeight) {
    if (!codec_ || !frame_ || !bgra || srcWidth <= 0 || srcHeight <= 0) return false;
    staged_ = Staged::None;

    if (codec_->pix_fmt == AV_PIX_FMT_D3D11) {
        // Textura NV12 livre do pool do FFmpeg: data[0] = textura, data[1] = fatia do array.
        av_frame_unref(frame_);
        if (!ensureProcessor(srcWidth, srcHeight)) return false;
        if (av_hwframe_get_buffer(hwFrames_, frame_, 0) < 0) return false;
        auto* target = reinterpret_cast<ID3D11Texture2D*>(frame_->data[0]);
        const auto slice = static_cast<UINT>(reinterpret_cast<intptr_t>(frame_->data[1]));
        if (!blt(bgra, target, slice)) return false;
        staged_ = Staged::HwFrame;
        return true;
    }

    // Encoder de software: o NV12 (ou o BGRA, sem processador de vídeo) é copiado para uma textura legível pela CPU.
    // A leitura (Map) fica para encodeConverted(), fora do lock da captura.
    if (useProcessor_) {
        if (!ensureProcessor(srcWidth, srcHeight)) return false;
        if (!ensureTexture(gpuNv12_, DXGI_FORMAT_NV12, width_, height_, false) ||
            !ensureTexture(stagingNv12_, DXGI_FORMAT_NV12, width_, height_, true)) {
            return false;
        }
        if (!blt(bgra, gpuNv12_.Get(), 0)) return false;
        context_->CopyResource(stagingNv12_.Get(), gpuNv12_.Get());
        staged_ = Staged::Nv12;
        return true;
    }

    if (!ensureTexture(stagingBgra_, DXGI_FORMAT_B8G8R8A8_UNORM, srcWidth, srcHeight, true)) return false;
    const D3D11_BOX box{0, 0, 0, static_cast<UINT>(srcWidth), static_cast<UINT>(srcHeight), 1};
    context_->CopySubresourceRegion(stagingBgra_.Get(), 0, 0, 0, 0, bgra, 0, &box);
    stagedWidth_ = srcWidth;
    stagedHeight_ = srcHeight;
    staged_ = Staged::Bgra;
    return true;
}

bool VideoEncoder::fillSoftwareFrame() {
    // O encoder pode ainda segurar o buffer do frame anterior: garante um buffer só nosso.
    if (av_frame_make_writable(frame_) < 0) return false;

    if (staged_ == Staged::Nv12) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(stagingNv12_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        const auto* source = static_cast<const uint8_t*>(mapped.pData);
        // NV12 mapeado: plano Y (height linhas) seguido do plano UV entrelaçado (height/2 linhas), mesmo pitch.
        for (int y = 0; y < height_; ++y) {
            std::memcpy(frame_->data[0] + y * frame_->linesize[0], source + y * mapped.RowPitch, width_);
        }
        const uint8_t* uv = source + static_cast<size_t>(mapped.RowPitch) * height_;
        for (int y = 0; y < height_ / 2; ++y) {
            std::memcpy(frame_->data[1] + y * frame_->linesize[1], uv + y * mapped.RowPitch, width_);
        }
        context_->Unmap(stagingNv12_.Get(), 0);
        return true;
    }

    // BGRA -> NV12 com escala (vizinho mais próximo) na CPU: caminho de quem não tem nem processador de vídeo.
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(stagingBgra_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    const auto* source = static_cast<const uint8_t*>(mapped.pData);
    std::vector<int> columns(static_cast<size_t>(width_));
    for (int x = 0; x < width_; ++x) {
        columns[static_cast<size_t>(x)] = std::min(stagedWidth_ - 1, static_cast<int>(int64_t(x) * stagedWidth_ / width_));
    }
    auto row = [&](int y) {
        const int sourceY = std::min(stagedHeight_ - 1, static_cast<int>(int64_t(y) * stagedHeight_ / height_));
        return source + static_cast<size_t>(sourceY) * mapped.RowPitch;
    };
    for (int y = 0; y < height_; y += 2) {
        const uint8_t* top = row(y);
        const uint8_t* bottom = row(std::min(y + 1, height_ - 1));
        uint8_t* lumaTop = frame_->data[0] + y * frame_->linesize[0];
        uint8_t* lumaBottom = frame_->data[0] + std::min(y + 1, height_ - 1) * frame_->linesize[0];
        uint8_t* chroma = frame_->data[1] + (y / 2) * frame_->linesize[1];
        for (int x = 0; x < width_; x += 2) {
            int sumR = 0, sumG = 0, sumB = 0;
            for (int dx = 0; dx < 2; ++dx) {
                const int column = columns[static_cast<size_t>(std::min(x + dx, width_ - 1))] * 4;
                const uint8_t* a = top + column;      // BGRA
                const uint8_t* b = bottom + column;
                lumaTop[x + dx] = lumaOf(a[2], a[1], a[0]);
                lumaBottom[x + dx] = lumaOf(b[2], b[1], b[0]);
                sumR += a[2] + b[2];
                sumG += a[1] + b[1];
                sumB += a[0] + b[0];
            }
            const int r = sumR / 4, g = sumG / 4, b = sumB / 4;
            chroma[x] = clampByte(128 + ((-26 * r - 87 * g + 112 * b + 128) >> 8));
            chroma[x + 1] = clampByte(128 + ((112 * r - 102 * g - 10 * b + 128) >> 8));
        }
    }
    context_->Unmap(stagingBgra_.Get(), 0);
    return true;
}

bool VideoEncoder::encodeConverted(int64_t ptsUs, const PacketSink& sink) {
    if (!codec_ || staged_ == Staged::None) return false;
    if (staged_ != Staged::HwFrame && !fillSoftwareFrame()) {
        staged_ = Staged::None;
        return false;
    }

    // Keyframe a cada 1 s de tempo real. O gop_size conta frames, e com captura VFR
    // (WGC só entrega frame quando a tela muda) isso faria os keyframes caírem em tempos irregulares.
    const bool requested = keyframeRequested_.exchange(false);
    const bool keyframe = requested || !hasKeyframe_ || ptsUs - lastKeyframePts_ >= 1000000;
    if (keyframe) {
        frame_->pict_type = AV_PICTURE_TYPE_I;
        lastKeyframePts_ = ptsUs;
        hasKeyframe_ = true;
    } else {
        frame_->pict_type = AV_PICTURE_TYPE_NONE;
    }

    frame_->pts = ptsUs;
    // O encoder guarda a própria referência do frame (textura ou buffer) até terminar de codificá-lo.
    const int sendResult = avcodec_send_frame(codec_, frame_);
    // Frame de hardware: a textura volta ao pool quando o encoder soltar. O de software é reaproveitado.
    if (staged_ == Staged::HwFrame) av_frame_unref(frame_);
    staged_ = Staged::None;
    if (sendResult < 0) return false;

    return drain(sink);
}

bool VideoEncoder::flush(const PacketSink& sink) {
    if (!codec_) return false;
    if (avcodec_send_frame(codec_, nullptr) < 0) return false;
    return drain(sink);
}

bool VideoEncoder::drain(const PacketSink& sink) {
    AVPacket* packet = av_packet_alloc();
    if (!packet) return false;

    bool ok = true;
    for (;;) {
        const int result = avcodec_receive_packet(codec_, packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
        if (result < 0) {
            ok = false;
            break;
        }
        // Sem B-frames a ordem de decodificação é a de apresentação: dts == pts.
        // Isso evita dts irregular do encoder com captura VFR (o muxer rejeitava alguns pacotes no início).
        if (packet->pts != AV_NOPTS_VALUE) packet->dts = packet->pts;
        const bool keepGoing = sink(packet);
        av_packet_unref(packet);
        if (!keepGoing) {
            ok = false;
            break;
        }
    }

    av_packet_free(&packet);
    return ok;
}
