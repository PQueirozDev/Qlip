#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

// Encoder H.264 que funciona em qualquer PC. Os encoders são tentados nesta ordem, e fica o primeiro que abre
// e codifica um frame de teste:
//   1. NVENC (h264_nvenc), placas NVIDIA
//   2. AMF (h264_amf), placas AMD
//   3. Media Foundation por hardware (h264_mf): Intel e outras placas com encoder de vídeo
//   4. Media Foundation por software: o encoder H.264 do Windows, na CPU (PC sem placa de vídeo)
// Nos três primeiros, a textura BGRA da captura vira NV12 (com escala) no processador de vídeo do D3D11, numa
// textura que o encoder lê direto: nenhum pixel passa pela CPU. No de software, o NV12 é copiado para a memória.
// Sem processador de vídeo (adaptador básico do Windows), a conversão e a escala também são feitas na CPU.
// A variável de ambiente QLIP_ENCODER (nvenc, amf, mf, mfsw) força um encoder, para testes.
class VideoEncoder {
public:
    struct Config {
        int width = 1920;
        int height = 1080;
        int fps = 60;
        int bitrateKbps = 12000;
    };

    enum class Backend { None, Nvenc, Amf, MediaFoundationHw, MediaFoundationSw };

    // Recebe cada pacote pronto. Retorna false para interromper a codificação.
    using PacketSink = std::function<bool(AVPacket*)>;

    VideoEncoder() = default;
    ~VideoEncoder();

    // device: o dispositivo D3D11 da captura (as texturas de origem precisam ser dele).
    bool open(const Config& config, ID3D11Device* device, std::string* error);
    void close();

    // Converte a textura BGRA para NV12 no tamanho de saída. Enfileira trabalho no contexto D3D:
    // chamar com o contexto travado (dentro de ScreenCapture::useSlot).
    bool convert(ID3D11Texture2D* bgra, int srcWidth, int srcHeight);
    // Codifica o frame da última convert(). ptsUs: tempo do frame em microssegundos desde o início.
    bool encodeConverted(int64_t ptsUs, const PacketSink& sink);
    // Envia o restante dos pacotes que o encoder ainda guarda.
    bool flush(const PacketSink& sink);

    // O próximo frame sai como IDR (ex.: uma gravação começando no meio de um pipeline já ativo).
    void requestKeyframe() { keyframeRequested_ = true; }

    // Parâmetros usados pelo muxer (SPS/PPS e time base).
    const AVCodecContext* codecContext() const { return codec_; }

    Backend backend() const { return backend_; }
    static const wchar_t* backendName(Backend backend);

private:
    // O que a última convert() deixou pronto para encodeConverted().
    enum class Staged { None, HwFrame, Nv12, Bgra };

    bool openBackend(Backend backend, std::string* error);
    bool probe(std::vector<uint8_t>* extradata, std::string* error);
    void closeCodec();
    bool ensureHwFrames(std::string* error);
    bool processorSupported();

    bool drain(const PacketSink& sink);
    bool ensureProcessor(int srcWidth, int srcHeight);
    bool blt(ID3D11Texture2D* bgra, ID3D11Texture2D* target, UINT slice);
    ID3D11VideoProcessorOutputView* outputView(ID3D11Texture2D* texture, UINT arraySlice);
    bool ensureTexture(Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture, DXGI_FORMAT format, int width, int height,
                       bool staging);
    bool fillSoftwareFrame();

    Config config_;
    Backend backend_ = Backend::None;
    AVCodecContext* codec_ = nullptr;
    AVBufferRef* hwDevice_ = nullptr;
    AVBufferRef* hwFrames_ = nullptr;
    AVFrame* frame_ = nullptr;   // frame convertido, à espera de encodeConverted()
    Staged staged_ = Staged::None;
    int stagedWidth_ = 0;        // tamanho da origem copiada em stagingBgra_
    int stagedHeight_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> videoDevice_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> videoContext_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
    int processorSrcWidth_ = 0;
    int processorSrcHeight_ = 0;
    bool useProcessor_ = false;
    // Encoder de software: NV12 convertido na GPU e a cópia legível pela CPU.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> gpuNv12_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingNv12_;
    // Sem processador de vídeo: cópia BGRA legível pela CPU.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingBgra_;
    // Views por textura (as texturas ficam referenciadas aqui: o ponteiro nunca é reaproveitado por outra).
    struct InputView {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> view;
    };
    std::vector<InputView> inputViews_;
    std::map<UINT, Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView>> outputViews_;

    int width_ = 0;
    int height_ = 0;
    int64_t lastKeyframePts_ = 0;
    bool hasKeyframe_ = false;
    std::atomic<bool> keyframeRequested_{false};
};
