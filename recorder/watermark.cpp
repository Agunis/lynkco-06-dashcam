#include "watermark.h"

#include <cstdio>
#include <cstring>

#include "font8x8_basic.h"

namespace {
constexpr int kCharW = 8;
constexpr int kCharH = 8;

inline bool glyphPixel(int ch, int row, int col) {
    if (ch < 0 || ch > 127) ch = '?';
    unsigned char bits = (unsigned char)font8x8_basic[ch][row];
    return ((bits >> col) & 1) != 0;
}
}  // namespace

Watermark::Watermark(std::string label) : label_(std::move(label)) {
    textH_ = kCharH * scaleY_;
    rebuild(0);  // 先排一次，保证第一帧就有字
}

void Watermark::rebuild(time_t now) {
    struct tm tmv;
    localtime_r(&now, &tmv);
    char timeBuf[32];
    strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", &tmv);

    std::string text = timeBuf;
    text += "  ";
    text += label_;
    if (!extra_.empty()) {
        text += "  ";
        text += extra_;
    }

    int chars = (int)text.size();
    int charW = kCharW * scaleX_;
    textW_ = chars * charW;
    size_t total = (size_t)textW_ * textH_;
    mask_.assign(total, 0);
    outline_.assign(total, 0);

    for (int ci = 0; ci < chars; ci++) {
        int ch = (unsigned char)text[ci];
        int baseX = ci * charW;
        for (int row = 0; row < kCharH; row++) {
            for (int col = 0; col < kCharW; col++) {
                if (!glyphPixel(ch, row, col)) continue;
                for (int dy = 0; dy < scaleY_; dy++) {
                    int y = row * scaleY_ + dy;
                    for (int dx = 0; dx < scaleX_; dx++) {
                        int x = baseX + col * scaleX_ + dx;
                        mask_[(size_t)y * textW_ + x] = 1;
                    }
                }
            }
        }
    }

    // 描边：文字外扩 1 像素（只做一次，不必每帧算）
    for (int y = 0; y < textH_; y++) {
        for (int x = 0; x < textW_; x++) {
            if (!mask_[(size_t)y * textW_ + x]) continue;
            for (int oy = -1; oy <= 1; oy++) {
                for (int ox = -1; ox <= 1; ox++) {
                    int nx = x + ox, ny = y + oy;
                    if (nx < 0 || ny < 0 || nx >= textW_ || ny >= textH_) continue;
                    outline_[(size_t)ny * textW_ + nx] = 1;
                }
            }
        }
    }
    stamp_ = now;
}


void Watermark::setVehicle(const std::string& v) {
    if (v == vehicle_) return;
    vehicle_ = v;
    vMask_.clear();
    vOutline_.clear();
    vW_ = 0;
    vH_ = 0;
    if (!vehicle_.empty()) {
        const int charW = kCharW * scaleX_;
        vW_ = (int)vehicle_.size() * charW;
        vH_ = kCharH * scaleY_;
        vMask_.assign((size_t)vW_ * vH_, 0);
        vOutline_.assign((size_t)vW_ * vH_, 0);
        for (int ci = 0; ci < (int)vehicle_.size(); ci++) {
            int ch = (unsigned char)vehicle_[ci];
            int baseX = ci * charW;
            for (int row = 0; row < kCharH; row++) {
                for (int col = 0; col < kCharW; col++) {
                    if (!glyphPixel(ch, row, col)) continue;
                    for (int dy = 0; dy < scaleY_; dy++) {
                        int y = row * scaleY_ + dy;
                        for (int dx = 0; dx < scaleX_; dx++) {
                            int x = baseX + col * scaleX_ + dx;
                            vMask_[(size_t)y * vW_ + x] = 1;
                        }
                    }
                }
            }
        }
        for (int y = 0; y < vH_; y++) {
            for (int x = 0; x < vW_; x++) {
                if (!vMask_[(size_t)y * vW_ + x]) continue;
                for (int oy = -1; oy <= 1; oy++) {
                    for (int ox = -1; ox <= 1; ox++) {
                        int nx = x + ox, ny = y + oy;
                        if (nx < 0 || ny < 0 || nx >= vW_ || ny >= vH_) continue;
                        vOutline_[(size_t)ny * vW_ + nx] = 1;
                    }
                }
            }
        }
    }
}

void Watermark::setExtra(const std::string& extra) {
    if (extra == extra_) return;
    extra_ = extra;
    stamp_ = -1;   // 强制下一次 draw 重排
}

void Watermark::draw(uint8_t* y, int width, int height) {
    if (y == nullptr || textW_ <= 0) return;

    time_t now = time(nullptr);
    if (now != stamp_) rebuild(now);

    // 车辆信息行（小字，画在主行上方）
    if (vW_ > 0 && !vMask_.empty()) {
        int vx = 22;
        if (vx + vW_ > width) vx = width - vW_ - 4;
        if (vx < 0) vx = 0;
        int vy = height - textH_ - 22 - vH_ - 6;
        for (int ty = 0; ty < vH_; ty++) {
            int py = vy + ty;
            if (py < 0 || py >= height) continue;
            uint8_t* row = y + (size_t)py * width;
            for (int tx = 0; tx < vW_; tx++) {
                int px = vx + tx;
                if (px < 0 || px >= width) continue;
                size_t idx = (size_t)ty * vW_ + tx;
                if (vMask_[idx]) row[px] = 240;
                else if (vOutline_[idx]) row[px] = 16;
            }
        }
    }

    int x0 = 22;
    int y0 = height - textH_ - 22;
    if (x0 + textW_ > width) x0 = width - textW_ - 4;
    if (x0 < 0) x0 = 0;

    // 只画描边 + 白字，不铺黑底，避免挡住画面
    for (int ty = 0; ty < textH_; ty++) {
        int py = y0 + ty;
        if (py < 0 || py >= height) continue;
        uint8_t* row = y + (size_t)py * width;
        for (int tx = 0; tx < textW_; tx++) {
            int px = x0 + tx;
            if (px < 0 || px >= width) continue;
            size_t idx = (size_t)ty * textW_ + tx;
            if (mask_[idx]) {
                row[px] = 240;
            } else if (outline_[idx]) {
                row[px] = 16;
            }
        }
    }
}
