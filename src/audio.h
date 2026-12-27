#ifndef ZELDA3_AUDIO_H_
#define ZELDA3_AUDIO_H_

#include "types.h"

bool ZeldaIsPlayingMusicTrack(uint8 track);
bool ZeldaIsPlayingMusicTrackWithBug(uint8 track);
void ZeldaPlayMusicTrack(uint8 track);
bool ZeldaIsMusicPlaying();

// Generates one SNES frame (534 samples @ 32 kHz) of SPC/DSP audio and
// resamples it to |samples| frames of |channels| interleaved int16.
void ZeldaRenderAudio(int16 *audio_buffer, int samples, int channels);
void ZeldaPopApuStatePublic();
void ZeldaDiscardUnusedAudioFrames();
void ZeldaRestoreMusicAfterLoad_Locked(bool is_reset);
void ZeldaPushApuState();

#endif  // ZELDA3_AUDIO_H_
