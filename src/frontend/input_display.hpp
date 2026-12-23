// SPDX-License-Identifier: MIT
#pragma once
// Input display: the buttons the game received this frame, drawn as a small ARGB
// overlay (one row per pad, plus mouse and Super Scope when those are plugged in).
#include "frontend/game_window.hpp"
#include "speedrun/movie.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace bitforge::frontend {

inline constexpr float kInputDisplayHeightShare = 0.18f;

// Opposite corner of `c`, used as the default so the input display sits away from the timer.
auto opposite_corner(Corner c) -> Corner;

// Overlay image for `in`. Empty when nothing is plugged in. `width`/`height` are set.
auto render_input_display(const speedrun::FrameInput& in, int& width, int& height) -> std::vector<uint32_t>;

// Alpha-blend `src` (ARGB) onto `dst` (XRGB) at (`x`, `y`), clipped to the destination.
auto blit_overlay(uint32_t* dst, int dst_w, int dst_h, const uint32_t* src, int src_w, int src_h, int x, int y) -> void;

// Super Scope aim as a small dot on an XRGB picture. No-op when offscreen.
auto draw_scope_dot(uint32_t* pixels, int width, int height, int lines, int x, int y) -> void;

// Where a `img_w` x `img_h` overlay sits in a `pic_w` x `pic_h` picture, in picture pixels.
auto input_display_origin(int img_w, int img_h, Corner corner, int pic_w, int pic_h) -> std::pair<int, int>;

}  // namespace bitforge::frontend
