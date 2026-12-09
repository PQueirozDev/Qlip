#include "ui/SoundCues.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include <windows.h>
#include <mmsystem.h>

namespace sounds {
namespace {

constexpr int kRate = 44100;
constexpr double kPi = 3.14159265358979323846;
// Pico de cerca de -14 dBFS: audível por cima do jogo sem assustar no fone.
constexpr double kAmplitude = 0.2;

struct Note {
    double hz;  // 0 = pausa
    int ms;
};

void putU16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFF));
    out.push_back(static_cast<uint8_t>(value >> 8));
}

void putU32(std::vector<uint8_t>& out, uint32_t value) {
    putU16(out, static_cast<uint16_t>(value & 0xFFFF));
    putU16(out, static_cast<uint16_t>(value >> 16));
}

void putTag(std::vector<uint8_t>& out, const char (&tag)[5]) {
    out.insert(out.end(), tag, tag + 4);
}

// Notas em sequência, cada uma com ataque curto e decaimento (som de "sino", sem estalos), em WAV PCM 16 bits mono.
// buzz acrescenta a oitava acima, para o som de erro soar mais áspero.
std::vector<uint8_t> render(std::initializer_list<Note> notes, double buzz = 0.0) {
    std::vector<int16_t> samples;
    const int attack = kRate * 4 / 1000;
    const int release = kRate * 3 / 1000;
    for (const Note& note : notes) {
        const int count = kRate * note.ms / 1000;
        for (int i = 0; i < count; ++i) {
            if (note.hz <= 0.0) {
                samples.push_back(0);
                continue;
            }
            double envelope = i < attack ? static_cast<double>(i) / attack : std::exp(-4.0 * (i - attack) / count);
            if (count - i < release) envelope *= static_cast<double>(count - i) / release;  // termina em zero
            const double t = static_cast<double>(i) / kRate;
            const double wave = (std::sin(2.0 * kPi * note.hz * t) + buzz * std::sin(4.0 * kPi * note.hz * t)) / (1.0 + buzz);
            samples.push_back(static_cast<int16_t>(std::lround(wave * envelope * kAmplitude * 32767.0)));
        }
    }

    const auto dataBytes = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
    std::vector<uint8_t> wav;
    wav.reserve(44 + dataBytes);
    putTag(wav, "RIFF");
    putU32(wav, 36 + dataBytes);
    putTag(wav, "WAVE");
    putTag(wav, "fmt ");
    putU32(wav, 16);         // tamanho do bloco fmt
    putU16(wav, 1);          // PCM
    putU16(wav, 1);          // mono
    putU32(wav, kRate);
    putU32(wav, kRate * 2);  // bytes por segundo
    putU16(wav, 2);          // bytes por amostra
    putU16(wav, 16);         // bits por amostra
    putTag(wav, "data");
    putU32(wav, dataBytes);
    for (int16_t sample : samples) putU16(wav, static_cast<uint16_t>(sample));
    return wav;
}

// Notas (Hz): G5 784, A5 880, C6 1047, D6 1175, E6 1319, G6 1568, A6 1760.
// Ligar sobe, desligar desce; o clipe salvo é um arpejo curto; o erro é grave e duplo.
const std::vector<uint8_t>& cueData(Cue cue) {
    static const std::array<std::vector<uint8_t>, 7> cues = {
        std::vector<uint8_t>{},
        render({{1046.5, 70}, {1568.0, 120}}),
        render({{1568.0, 70}, {1046.5, 120}}),
        render({{880.0, 55}, {1318.5, 55}, {1760.0, 140}}),
        render({{784.0, 90}, {1174.7, 150}}),
        render({{1174.7, 90}, {784.0, 150}}),
        render({{329.6, 110}, {0.0, 45}, {329.6, 150}}, 0.5),
    };
    return cues[static_cast<size_t>(cue)];
}

}  // namespace

void play(Cue cue) {
    if (cue == Cue::None) return;
    // SND_MEMORY + SND_ASYNC: os dados precisam continuar válidos durante o som (são estáticos).
    const std::vector<uint8_t>& wav = cueData(cue);
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

}  // namespace sounds
