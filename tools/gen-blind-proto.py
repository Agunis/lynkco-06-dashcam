#!/usr/bin/env python3
# gen-blind-proto.py — 从 protocols/blind_proto.json 生成补盲流帧头的两侧常量。
#
# 补盲帧头原来在引擎 C++（BlindShare.h）和 App Java（BlindSpotService.java）各写一份，
# 改头就是两边都改、漏一边就黑屏。现在只有 json 是手写来源：
#   protocols/blind_proto.h                         C++（namespace blindproto）
#   player/src/com/dashcam/viewer/BlindProto.java   Java（com.dashcam.viewer）
# 生成结果入库，构建不依赖 python；改了 json 就重跑本脚本，不要手改生成文件。
# 输出不含时间戳、按 json 顺序生成，重复运行字节一致。
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SPEC = ROOT / "protocols" / "blind_proto.json"
CPP_OUT = ROOT / "protocols" / "blind_proto.h"
JAVA_OUT = ROOT / "player" / "src" / "com" / "dashcam" / "viewer" / "BlindProto.java"

BANNER = "由 tools/gen-blind-proto.py 从 protocols/blind_proto.json 生成，不要手改。"

TYPE_BYTES = {"u8": 1, "u16": 2, "u32": 4}
CPP_TYPE = {"u8": "uint8_t", "u16": "uint16_t", "u32": "uint32_t"}


def die(msg):
    sys.stderr.write("gen-blind-proto: %s\n" % msg)
    sys.exit(1)


def camel(name):
    return "".join(p[:1].upper() + p[1:] for p in name.split("_"))


def one_line(text):
    return " ".join(str(text).split()) if text is not None else ""


def load():
    try:
        spec = json.loads(SPEC.read_text(encoding="utf-8"))
    except FileNotFoundError:
        die("找不到 %s" % SPEC)
    except ValueError as e:
        die("%s 不是合法 JSON: %s" % (SPEC, e))

    if spec.get("byte_order") != "little":
        die("byte_order 目前只支持 little")

    try:
        magic = int(str(spec["magic"]), 0)
    except (KeyError, ValueError):
        die("magic 缺失或不是整数（例如 \"0x12345678\"）")
    if not 0 <= magic <= 0xFFFFFFFF:
        die("magic 超出 u32 范围")

    header_bytes = spec.get("header_bytes")
    if not isinstance(header_bytes, int) or header_bytes <= 0:
        die("header_bytes 必须是正整数")

    fields = spec.get("fields")
    if not isinstance(fields, list) or not fields:
        die("fields 不能为空")

    layout = []
    offset = 0
    seen = set()
    for f in fields:
        name = f.get("name")
        ftype = f.get("type")
        if not name or not isinstance(name, str):
            die("字段缺 name: %r" % (f,))
        if name in seen:
            die("字段重名: %s" % name)
        seen.add(name)
        if ftype not in TYPE_BYTES:
            die("字段 %s 的类型 %r 不支持（可用 u8/u16/u32）" % (name, ftype))
        count = f.get("count", 1)
        if not isinstance(count, int) or count <= 0:
            die("字段 %s 的 count 必须是正整数" % name)
        size = TYPE_BYTES[ftype] * count
        # 线上布局不能有隐式对齐填充，否则 C++ struct 和 wire 对不上
        if size > 1 and offset % TYPE_BYTES[ftype] != 0:
            die("字段 %s 在偏移 %d 处没有按 %d 字节对齐，需要显式 padding 字段"
                % (name, offset, TYPE_BYTES[ftype]))
        layout.append({"name": name, "type": ftype, "count": count,
                       "offset": offset, "size": size, "desc": one_line(f.get("desc"))})
        offset += size
    if offset != header_bytes:
        die("header_bytes=%d，但字段合计 %d 字节" % (header_bytes, offset))

    sides = spec.get("sides") or []
    if not sides:
        die("sides 不能为空")
    values = set()
    for s in sides:
        v = s.get("value")
        if not isinstance(v, int) or not 0 <= v <= 0xFF or v in values:
            die("side %r 的 value 必须是唯一的 u8" % (s.get("name"),))
        values.add(v)
    formats = spec.get("formats") or []
    for f in formats:
        v = f.get("value")
        if not isinstance(v, int) or not 0 <= v <= 0xFF:
            die("format %r 的 value 必须是 u8" % (f.get("name"),))

    return spec, magic, header_bytes, layout, sides, formats


def gen_cpp(magic, header_bytes, layout, sides, formats):
    ascii_magic = magic.to_bytes(4, "little").decode("latin-1")
    out = []
    out.append("// %s" % BANNER)
    out.append("// 补盲流帧头（引擎 BlindShare -> App BlindSpotService），小端序，共 %d 字节。" % header_bytes)
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstddef>")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace blindproto {")
    out.append("")
    out.append("// 线上帧头。字段顺序、宽度、偏移都来自 protocols/blind_proto.json；")
    out.append("// 下面的 static_assert 保证编译器没有插隐式 padding（否则和 wire 对不上）。")
    out.append("struct Header {")
    for f in layout:
        if f["count"] > 1:
            decl = "    %s %s[%d];" % (CPP_TYPE[f["type"]], f["name"], f["count"])
        else:
            decl = "    %s %s;" % (CPP_TYPE[f["type"]], f["name"])
        out.append(decl + (("  // " + f["desc"]) if f["desc"] else ""))
    out.append("};")
    out.append("")
    out.append("static_assert(sizeof(Header) == %d, \"补盲帧头必须是 %d 字节\");" % (header_bytes, header_bytes))
    for f in layout:
        out.append("static_assert(offsetof(Header, %s) == %d, \"%s 的偏移与 blind_proto.json 不符\");"
                   % (f["name"], f["offset"], f["name"]))
    out.append("")
    out.append("// magic '%s'" % ascii_magic)
    out.append("inline constexpr uint32_t kMagic = 0x%08Xu;" % magic)
    out.append("inline constexpr uint32_t kHeaderBytes = %d;" % header_bytes)
    out.append("")
    out.append("// side 字段取值")
    out.append("enum : uint8_t {")
    for s in sides:
        out.append("    kSide%s = %d,%s" % (camel(s["name"]), s["value"],
                                           ("  // " + one_line(s.get("desc"))) if s.get("desc") else ""))
    out.append("};")
    if formats:
        out.append("")
        out.append("// reserved[0]：负载像素格式")
        for f in formats:
            out.append("inline constexpr uint8_t kFormat%s = %d;%s"
                       % (camel(f["name"]), f["value"],
                          ("  // " + one_line(f.get("desc"))) if f.get("desc") else ""))
    out.append("")
    out.append("}  // namespace blindproto")
    out.append("")
    return "\n".join(out)


def gen_java(magic, header_bytes, layout, sides, formats):
    ascii_magic = magic.to_bytes(4, "little").decode("latin-1")
    names = " / ".join(f["name"] + ("[%d]" % f["count"] if f["count"] > 1 else "") for f in layout)
    out = []
    out.append("// %s" % BANNER)
    out.append("package com.dashcam.viewer;")
    out.append("")
    out.append("/**")
    out.append(" * 补盲流帧头常量（引擎 BlindShare -> App BlindSpotService），小端序。")
    out.append(" * %d 字节：%s。" % (header_bytes, names))
    out.append(" */")
    out.append("public final class BlindProto {")
    out.append("    private BlindProto() {}")
    out.append("")
    out.append("    /** magic '%s' */" % ascii_magic)
    out.append("    public static final int MAGIC = 0x%08X;" % magic)
    out.append("    public static final int HEADER_BYTES = %d;" % header_bytes)
    out.append("")
    out.append("    // side 字段取值")
    for s in sides:
        desc = one_line(s.get("desc"))
        out.append("    public static final int SIDE_%s = %d;%s"
                   % (s["name"].upper(), s["value"], ("  // " + desc) if desc else ""))
    if formats:
        out.append("")
        out.append("    // reserved[0]：负载像素格式")
        for f in formats:
            desc = one_line(f.get("desc"))
            out.append("    public static final int FORMAT_%s = %d;%s"
                       % (f["name"].upper(), f["value"], ("  // " + desc) if desc else ""))
    out.append("")
    out.append("    // 字段在帧头里的字节偏移，解析时不用手写数字")
    for f in layout:
        out.append("    public static final int OFFSET_%s = %d;" % (f["name"].upper(), f["offset"]))
    if "size" in [f["name"] for f in layout]:
        out.append("")
        out.append("    /** size=0 表示心跳（没有负载） */")
        out.append("    public static final int SIZE_HEARTBEAT = 0;")
    out.append("")
    out.append("}")
    out.append("")
    return "\n".join(out)


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    # 强制 LF：生成文件入库后不该因为平台换行差异产生 diff
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def main():
    spec, magic, header_bytes, layout, sides, formats = load()
    write(CPP_OUT, gen_cpp(magic, header_bytes, layout, sides, formats))
    write(JAVA_OUT, gen_java(magic, header_bytes, layout, sides, formats))
    print("生成 %s" % CPP_OUT.relative_to(ROOT))
    print("生成 %s" % JAVA_OUT.relative_to(ROOT))


if __name__ == "__main__":
    main()
