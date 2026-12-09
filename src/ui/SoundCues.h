#pragma once

// Sons curtos de aviso (replay ligado, clipe salvo, gravação...), como os de apps de clipe para jogos.
// São gerados na memória na primeira vez (sem arquivos de som junto do exe) e tocados sem bloquear.
// Saem pelo dispositivo de reprodução padrão: com o som do sistema ligado, entram nas gravações e no replay.
namespace sounds {

enum class Cue { None, ReplayOn, ReplayOff, ClipSaved, RecordStart, RecordStop, Error };

// Toca o som sem esperar terminar; um som novo interrompe o anterior.
void play(Cue cue);

}  // namespace sounds
