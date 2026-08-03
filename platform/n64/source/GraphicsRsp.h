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
void n64_graphics_rsp_sync_for_cpu();
