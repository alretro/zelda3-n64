#ifndef ZELDA64_N64_VIDEO_H_
#define ZELDA64_N64_VIDEO_H_

#include <stdbool.h>
#include <stdint.h>

void N64Video_Init(void);
void N64Video_Close(void);
void N64Video_RenderFrame(void);
bool N64Video_IsActive(void);
void N64Video_SetPerfOverlay(uint32_t game_ms, uint32_t audio_ms, uint32_t video_ms,
                             uint32_t spr_ms, uint32_t bg_ms, uint32_t pix_ms);

#endif  // ZELDA64_N64_VIDEO_H_
