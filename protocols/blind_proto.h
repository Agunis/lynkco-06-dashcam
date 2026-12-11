// 由 tools/gen-blind-proto.py 从 protocols/blind_proto.json 生成，不要手改。
// 补盲流帧头（引擎 BlindShare -> App BlindSpotService），小端序，共 20 字节。
#pragma once

#include <cstddef>
#include <cstdint>

namespace blindproto {

// 线上帧头。字段顺序、宽度、偏移都来自 protocols/blind_proto.json；
// 下面的 static_assert 保证编译器没有插隐式 padding（否则和 wire 对不上）。
struct Header {
    uint32_t magic;  // 固定 magic 'DBL1'，用来识别流/重连对齐
    uint16_t width;  // 负载宽度（像素）
    uint16_t height;  // 负载高度（像素）
    uint8_t side;  // 转向状态，取值见 sides
    uint8_t reserved[3];  // reserved[0]=像素格式（见 formats），reserved[1..2] 保留置 0
    uint32_t size;  // 负载字节数；0 = 心跳（没有负载）
    uint32_t seq;  // 帧序号，心跳也递增
};

static_assert(sizeof(Header) == 20, "补盲帧头必须是 20 字节");
static_assert(offsetof(Header, magic) == 0, "magic 的偏移与 blind_proto.json 不符");
static_assert(offsetof(Header, width) == 4, "width 的偏移与 blind_proto.json 不符");
static_assert(offsetof(Header, height) == 6, "height 的偏移与 blind_proto.json 不符");
static_assert(offsetof(Header, side) == 8, "side 的偏移与 blind_proto.json 不符");
static_assert(offsetof(Header, reserved) == 9, "reserved 的偏移与 blind_proto.json 不符");
static_assert(offsetof(Header, size) == 12, "size 的偏移与 blind_proto.json 不符");
static_assert(offsetof(Header, seq) == 16, "seq 的偏移与 blind_proto.json 不符");

// magic 'DBL1'
inline constexpr uint32_t kMagic = 0x314C4244u;
inline constexpr uint32_t kHeaderBytes = 20;

// side 字段取值
enum : uint8_t {
    kSideNone = 0,  // 无信号（只发心跳，App 收起窗口）
    kSideLeft = 1,  // 左后
    kSideRight = 2,  // 右后
    kSideBoth = 3,  // 左右拼接（左在前、右在后）
};

// reserved[0]：负载像素格式
inline constexpr uint8_t kFormatRgb565 = 0;  // RGB565 像素
inline constexpr uint8_t kFormatYuyv = 1;  // YUYV422 原始数据（引擎当前实际发送）

}  // namespace blindproto
