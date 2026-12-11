// watermark.h — 把时间戳烧进画面（只改 Y 平面，纯灰度白字）
#pragma once

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

class Watermark {
  public:
    explicit Watermark(std::string label);

    // 每帧调用；内部按秒缓存文字位图，避免每帧重排
    void draw(uint8_t* yPlane, int width, int height);

    // 附加信息（车速/档位），变化时自动重排
    void setExtra(const std::string& extra);

    // 第二行：车辆信息（车速/档位/电量/油量/车内温度/胎压），小字号，画在主行上方
    void setVehicle(const std::string& v);

  private:
    void rebuild(time_t now);

    std::string label_;
    std::string extra_;
    std::string vehicle_;
    int vW_ = 0, vH_ = 0;           // 车辆信息行尺寸（8x8 不放大）
    std::vector<uint8_t> vMask_;
    std::vector<uint8_t> vOutline_;
    time_t stamp_ = -1;
    int scaleX_ = 2;        // 横向放大
    int scaleY_ = 3;        // 纵向放大（字更高，不显得扁）
    int textW_ = 0;
    int textH_ = 0;
    std::vector<uint8_t> mask_;     // 1 = 文字
    std::vector<uint8_t> outline_;  // 1 = 描边
};
