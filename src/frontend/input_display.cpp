// SPDX-License-Identifier: MIT
#include "frontend/input_display.hpp"
#include "frontend/font8x8.hpp"
#include "frontend/input.hpp"
#include "snes/controllers.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace bitforge::frontend {

namespace {

constexpr int kCell = 9;          // 8x8 glyph plus a 1-pixel gap
constexpr int kPad = 3;           // box padding
constexpr int kRowGap = 2;
constexpr uint32_t kBox = 0xA0101010;
constexpr uint32_t kOnFill = 0xFFE8E8E8;
constexpr uint32_t kOnText = 0xFF101010;
constexpr uint32_t kOffLine = 0xFFC0C0C0;
constexpr uint32_t kOffText = 0xFFC0C0C0;
constexpr uint32_t kLabel = 0xFFF0F0F0;
constexpr uint32_t kDot = 0xFFFFFFFF;
constexpr int kLabelChars = 2;

struct Cell {
    char glyph = ' ';
    bool on = false;
};

auto put(std::vector<uint32_t>& pixels, int width, int height, int x, int y, uint32_t color) -> void {
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    pixels[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = color;
}

auto fill_rect(std::vector<uint32_t>& pixels, int width, int height, int x, int y, int w, int h, uint32_t color) -> void {
    for (int dy = 0; dy < h; dy++) {
        for (int dx = 0; dx < w; dx++) put(pixels, width, height, x + dx, y + dy, color);
    }
}

auto stroke_rect(std::vector<uint32_t>& pixels, int width, int height, int x, int y, int w, int h, uint32_t color) -> void {
    for (int dx = 0; dx < w; dx++) {
        put(pixels, width, height, x + dx, y, color);
        put(pixels, width, height, x + dx, y + h - 1, color);
    }
    for (int dy = 0; dy < h; dy++) {
        put(pixels, width, height, x, y + dy, color);
        put(pixels, width, height, x + w - 1, y + dy, color);
    }
}

auto draw_glyph(std::vector<uint32_t>& pixels, int width, int height, int x, int y, char c, uint32_t color) -> void {
    const char glyph = c >= kFontFirstChar && c <= kFontLastChar ? c : '?';
    const auto& rows = kFont8x8[static_cast<size_t>(glyph - kFontFirstChar)];
    for (int gy = 0; gy < kFontGlyphSize; gy++) {
        for (int gx = 0; gx < kFontGlyphSize; gx++) {
            if ((rows[static_cast<size_t>(gy)] >> gx) & 1) put(pixels, width, height, x + gx, y + gy, color);
        }
    }
}

auto draw_cell(std::vector<uint32_t>& pixels, int width, int height, int x, int y, const Cell& cell) -> void {
    if (cell.on) fill_rect(pixels, width, height, x, y, kFontGlyphSize, kFontGlyphSize, kOnFill);
    else stroke_rect(pixels, width, height, x, y, kFontGlyphSize, kFontGlyphSize, kOffLine);
    draw_glyph(pixels, width, height, x, y, cell.glyph, cell.on ? kOnText : kOffText);
}

// SNES pad order as the overlay shows it: d-pad, Select/Start, face buttons, shoulders.
constexpr Cell kPadGlyphs[] = {{'U'}, {'D'}, {'L'}, {'R'}, {'s'}, {'S'}, {'B'}, {'Y'}, {'A'}, {'X'}, {'L'}, {'R'}};
constexpr uint16_t kPadMasks[] = {kUp, kDown, kLeft, kRight, 0x2000, 0x1000, 0x8000, 0x4000, 0x0080, 0x0040, 0x0020, 0x0010};

auto pad_cells(uint16_t buttons) -> std::vector<Cell> {
    std::vector<Cell> cells(std::begin(kPadGlyphs), std::end(kPadGlyphs));
    for (size_t i = 0; i < cells.size(); i++) cells[i].on = (buttons & kPadMasks[i]) != 0;
    return cells;
}

struct Row {
    std::string label;
    std::vector<Cell> cells;
    int arrow_dx = 0;
    int arrow_dy = 0;
    bool arrow = false;
};

auto devices_of(const speedrun::FrameInput& in) -> PortDevices {
    return {in.ports[0].device, in.ports[1].device};
}

auto collect_rows(const speedrun::FrameInput& in) -> std::vector<Row> {
    std::vector<Row> rows;
    const auto slots = pad_slots(devices_of(in));
    for (int i = 0; i < kPadCount; i++) {
        const PadSlot& slot = slots[static_cast<size_t>(i)];
        if (slot.port < 0) continue;
        const speedrun::PortInput& port = in.ports[static_cast<size_t>(slot.port)];
        Row row;
        row.label = std::to_string(i + 1);
        if (row.label.size() < static_cast<size_t>(kLabelChars)) row.label.insert(row.label.begin(), ' ');
        row.cells = pad_cells(port.words[static_cast<size_t>(slot.slot)]);
        rows.push_back(std::move(row));
    }
    for (int p = 0; p < static_cast<int>(speedrun::kMoviePorts); p++) {
        const speedrun::PortInput& port = in.ports[static_cast<size_t>(p)];
        if (port.device == bitforge::Device::Mouse) {
            Row row;
            row.label = "M" + std::to_string(p + 1);
            row.cells = {{'L', (port.words[2] & 1) != 0}, {'R', (port.words[2] & 2) != 0}};
            row.arrow = true;
            row.arrow_dx = static_cast<int16_t>(port.words[0]);
            row.arrow_dy = static_cast<int16_t>(port.words[1]);
            rows.push_back(std::move(row));
        } else if (port.device == bitforge::Device::SuperScope) {
            const bitforge::ScopeInput scope = speedrun::scope_from(port);
            Row row;
            row.label = "G" + std::to_string(p + 1);
            row.cells = {{'F', scope.fire}, {'C', scope.cursor}, {'T', scope.turbo}, {'P', scope.pause}};
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

auto arrow_glyph(int dx, int dy) -> char {
    if (dx == 0 && dy == 0) return '+';
    const int ax = std::abs(dx);
    const int ay = std::abs(dy);
    if (ax > ay * 2) return dx > 0 ? '>' : '<';
    if (ay > ax * 2) return dy > 0 ? 'v' : '^';
    if (dx > 0 && dy < 0) return '/';
    if (dx < 0 && dy > 0) return '/';
    return '\\';
}

}  // namespace

auto opposite_corner(Corner c) -> Corner {
    const CornerInfo& i = info(c);
    for (size_t n = 0; n < kCorners.size(); n++) {
        if (kCorners[n].right != i.right && kCorners[n].bottom != i.bottom) return static_cast<Corner>(n);
    }
    return Corner::BottomLeft;
}

auto render_input_display(const speedrun::FrameInput& in, int& width, int& height) -> std::vector<uint32_t> {
    const std::vector<Row> rows = collect_rows(in);
    if (rows.empty()) {
        width = height = 0;
        return {};
    }
    int cells = 0;
    for (const Row& row : rows) cells = std::max(cells, static_cast<int>(row.cells.size()) + (row.arrow ? 1 : 0));
    width = kPad * 2 + kLabelChars * kFontGlyphSize + 2 + cells * kCell;
    height = kPad * 2 + static_cast<int>(rows.size()) * kFontGlyphSize + (static_cast<int>(rows.size()) - 1) * kRowGap;
    std::vector<uint32_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height), kBox);
    int y = kPad;
    for (const Row& row : rows) {
        for (int i = 0; i < kLabelChars; i++) {
            const char c = i < static_cast<int>(row.label.size()) ? row.label[static_cast<size_t>(i)] : ' ';
            draw_glyph(pixels, width, height, kPad + i * kFontGlyphSize, y, c, kLabel);
        }
        int x = kPad + kLabelChars * kFontGlyphSize + 2;
        for (const Cell& cell : row.cells) {
            draw_cell(pixels, width, height, x, y, cell);
            x += kCell;
        }
        if (row.arrow) draw_cell(pixels, width, height, x, y, {arrow_glyph(row.arrow_dx, row.arrow_dy), row.arrow_dx != 0 || row.arrow_dy != 0});
        y += kFontGlyphSize + kRowGap;
    }
    return pixels;
}

auto blit_overlay(uint32_t* dst, int dst_w, int dst_h, const uint32_t* src, int src_w, int src_h, int x, int y) -> void {
    if (!dst || !src || dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0) return;
    for (int sy = 0; sy < src_h; sy++) {
        const int dy = y + sy;
        if (dy < 0 || dy >= dst_h) continue;
        for (int sx = 0; sx < src_w; sx++) {
            const int dx = x + sx;
            if (dx < 0 || dx >= dst_w) continue;
            const uint32_t p = src[static_cast<size_t>(sy) * static_cast<size_t>(src_w) + static_cast<size_t>(sx)];
            const uint32_t a = p >> 24;
            if (a == 0) continue;
            uint32_t& out = dst[static_cast<size_t>(dy) * static_cast<size_t>(dst_w) + static_cast<size_t>(dx)];
            if (a == 255) {
                out = p & 0x00FFFFFFu;
                continue;
            }
            const uint32_t ia = 255 - a;
            const uint32_t r = ((p >> 16) & 0xFF) * a + ((out >> 16) & 0xFF) * ia;
            const uint32_t g = ((p >> 8) & 0xFF) * a + ((out >> 8) & 0xFF) * ia;
            const uint32_t b = (p & 0xFF) * a + (out & 0xFF) * ia;
            out = ((r / 255) << 16) | ((g / 255) << 8) | (b / 255);
        }
    }
}

auto draw_scope_dot(uint32_t* pixels, int width, int height, int lines, int x, int y) -> void {
    if (!pixels || width <= 0 || height <= 0 || lines <= 0) return;
    const int sx = std::max(1, width / 256);
    const int sy = std::max(1, height / lines);
    const int cx = x * sx + sx / 2;
    const int cy = y * sy + sy / 2;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            const int px = cx + dx;
            const int py = cy + dy;
            if (px < 0 || py < 0 || px >= width || py >= height) continue;
            pixels[static_cast<size_t>(py) * static_cast<size_t>(width) + static_cast<size_t>(px)] = kDot;
        }
    }
}

auto input_display_origin(int img_w, int img_h, Corner corner, int pic_w, int pic_h) -> std::pair<int, int> {
    constexpr int kMargin = 4;
    const CornerInfo& c = info(corner);
    const int x = c.right ? pic_w - img_w - kMargin : kMargin;
    const int y = c.bottom ? pic_h - img_h - kMargin : kMargin;
    return {x, y};
}

}  // namespace bitforge::frontend
