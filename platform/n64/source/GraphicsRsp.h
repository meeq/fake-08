#pragma once

#include <cstdint>

// Experimental PICO framebuffer command processor. The CPU submits compact
// drawing commands to the normal rspq queue, so the audio overlay can preempt
// them through rspq's high-priority queue at command boundaries.
void n64_graphics_rsp_init();
bool n64_graphics_rsp_fill_rect(uint8_t* framebuffer,
                                int x1, int y1, int x2, int y2,
                                uint8_t color);
bool n64_graphics_rsp_blit_sprite(const uint8_t* spriteSheet,
                                  uint8_t* framebuffer,
                                  int sourceX, int sourceY,
                                  int destX, int destY,
                                  int width, int height,
                                  bool flipX, bool flipY);
// Queue an ordinary transparent-font text run. The caller has already
// resolved camera, clipping, and palette mapping; the CPU expands the small
// glyph rows and the RSP owns only packed framebuffer rows for this command.
// Runs longer than the bounded staging slot are rejected so a cart cannot
// monopolize the queue.
bool n64_graphics_rsp_text_run(const char* text, uint32_t length,
                               uint8_t* framebuffer, int x, int y,
                               uint8_t foreground,
                               int clipX0, int clipY0,
                               int clipX1, int clipY1);
#if defined(FAKE08_GFX_RSP_TEXT_TEST)
void n64_graphics_rsp_text_selftest();
#endif
void n64_graphics_rsp_sync_for_cpu();
