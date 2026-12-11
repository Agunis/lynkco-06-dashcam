// 单路 H.264 Annex-B -> fragmented MP4 writer（测试用）
// 不依赖 Android MediaMuxer；默认不启用，由 dashcamd 侧开关控制。
#pragma once
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace fmp4 {

struct FBox {
    std::vector<uint8_t> d;
    void u8(int v){ d.push_back((uint8_t)v); }
    void u16(int v){ u8(v>>8); u8(v); }
    void u32(uint32_t v){ u8(v>>24); u8(v>>16); u8(v>>8); u8(v); }
    void u64(uint64_t v){ u32((uint32_t)(v>>32)); u32((uint32_t)v); }
    void raw(const void* p,size_t n){ const uint8_t* b=(const uint8_t*)p; d.insert(d.end(),b,b+n); }
    void str(const char* s){ raw(s,strlen(s)); }
    size_t begin(const char* t){ size_t a=d.size(); u32(0); raw(t,4); return a; }
    size_t beginFull(const char* t,int ver=0,int flags=0){ size_t a=begin(t); u8(ver); u8(flags>>16); u8(flags>>8); u8(flags); return a; }
    void end(size_t a){ uint32_t n=(uint32_t)(d.size()-a); d[a]=n>>24; d[a+1]=n>>16; d[a+2]=n>>8; d[a+3]=n; }
};

class Writer {
public:
    Writer() = default;
    ~Writer(){ close(); }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    bool open(const std::string& path, int width, int height,
              const std::vector<uint8_t>& csd0, const std::vector<uint8_t>& csd1) {
        close();
        samples_.clear();
        seq_ = 0;
        decode_ = 0;
        fragStartPts_ = 0;
        lastPtsUs_ = -1;
        lastSeenUs_ = -1;
        pendingGapUs_ = 0;
        mvhdDurOff_ = -1;
        mdhdDurOff_ = -1;
        tkhdDurOff_ = -1;
        mehdDurOff_ = -1;
        path_ = path;
        width_ = width;
        height_ = height;
        sps_ = strip(csd0);
        pps_ = strip(csd1);
        if (sps_.size() < 4 || pps_.empty()) return false;
        profile_ = sps_[1]; compat_ = sps_[2]; level_ = sps_[3];
        fp_ = fopen(path.c_str(), "wb");
        if (!fp_) return false;
        setvbuf(fp_, nullptr, _IOFBF, 1 << 18);   // 256KB 缓冲，减少小写次数
        fchmod(fileno(fp_), 0666);
        writeInit();
        ok_ = fp_ != nullptr;
        return ok_;
    }

    bool isOpen() const { return fp_ != nullptr; }
    const std::string& path() const { return path_; }

    // data 是编码器输出的一个访问单元（Annex-B）
    bool addAnnexB(const uint8_t* data, size_t len, int64_t ptsUs, bool key) {
        if (!fp_) return false;
        std::vector<uint8_t> s;
        s.reserve(len + 16);
        size_t i = 0;
        bool any = false;
        while (i + 3 <= len) {
            if (data[i] == 0 && data[i+1] == 0 && data[i+2] == 1) {
                size_t start = i + 3;
                size_t j = start;
                while (j + 3 <= len) {
                    if (data[j] == 0 && data[j+1] == 0 && data[j+2] == 1) break;
                    j++;
                }
                size_t end = (j + 3 <= len) ? ((j > start && data[j-1] == 0) ? j - 1 : j) : len;
                if (end > start) {
                    int type = data[start] & 0x1f;
                    if (type != 7 && type != 8) {   // SPS/PPS 进 avcC，不进 sample
                        uint32_t n = (uint32_t)(end - start);
                        s.push_back((uint8_t)(n >> 24)); s.push_back((uint8_t)(n >> 16));
                        s.push_back((uint8_t)(n >> 8)); s.push_back((uint8_t)n);
                        s.insert(s.end(), data + start, data + end);
                        any = true;
                    }
                }
                i = start;
            } else {
                i++;
            }
        }
        // 只有 SPS/PPS/填充、没有图像数据的包（编码器每个 IDR 会额外发一个）：
        // 不写进文件，但它的时间也不能留在时间轴上——否则下一帧会变成 80ms 的"空洞"，
        // 播放时每个关键帧顿一下。把这段时长记下来，从下一帧的时长里扣掉。
        if (!any) {
            if (lastSeenUs_ >= 0 && ptsUs > lastSeenUs_) pendingGapUs_ += ptsUs - lastSeenUs_;
            lastSeenUs_ = ptsUs;
            return true;
        }
        if (lastSeenUs_ >= 0 && ptsUs > lastSeenUs_) { /* 正常帧，不累积 */ }
        lastSeenUs_ = ptsUs;
        Sample sm;
        sm.data.swap(s);
        sm.key = key;
        sm.ptsUs = ptsUs;
        sm.durMs = DUR;
        if (ptsUs > 0 && lastPtsUs_ >= 0) {
            int64_t deltaUs = ptsUs - lastPtsUs_ - pendingGapUs_;
            pendingGapUs_ = 0;
            if (deltaUs >= 1000 && deltaUs <= 500000) {
                sm.durMs = (uint32_t)((deltaUs + 500) / 1000);
                if (sm.durMs < 1) sm.durMs = 1;
                    if (sm.durMs > 500) sm.durMs = 500;
            }
        }
        lastPtsUs_ = ptsUs;
        pendingGapUs_ = 0;
        samples_.push_back(std::move(sm));
        if (samples_.size() >= 25) flushFragment();
        return true;
    }

    void close() {
        if (!fp_) return;
        flushFragment();
        patchDuration((uint32_t)decode_);
        fflush(fp_);
        fclose(fp_);
        fp_ = nullptr;
    }

private:
    struct Sample { std::vector<uint8_t> data; bool key=false; int64_t ptsUs=0; uint32_t durMs=DUR; };
    FILE* fp_ = nullptr;
    bool ok_ = false;
    std::string path_;
    int width_ = 1280, height_ = 800;
    int profile_ = 66, compat_ = 0, level_ = 51;
    std::vector<uint8_t> sps_, pps_;
    std::vector<Sample> samples_;
    uint32_t seq_ = 0;
    int64_t fragStartPts_ = 0;
    uint64_t decode_ = 0;
    int64_t lastPtsUs_ = -1;
    int64_t lastSeenUs_ = -1;    // 上一个编码器输出包（含被丢的配置包）的 PTS
    int64_t pendingGapUs_ = 0;   // 被丢掉的配置包占用的时长，从下一帧扣回
    long mvhdDurOff_ = -1;
    long mdhdDurOff_ = -1;
    long tkhdDurOff_ = -1;
    long mehdDurOff_ = -1;
    static const int TIMESCALE = 1000;
    static const uint32_t DUR = 40;

    static std::vector<uint8_t> strip(const std::vector<uint8_t>& in) {
        size_t i = 0;
        while (i + 3 <= in.size() && !(in[i] == 0 && in[i+1] == 0 && in[i+2] == 1)) i++;
        if (i + 3 <= in.size()) {
            size_t st = i + 3;
            if (st < in.size() && in[st] == 0) st++;
            return std::vector<uint8_t>(in.begin() + st, in.end());
        }
        return in;
    }

    void put(const FBox& b) {
        if (fp_ && !b.d.empty() && fwrite(b.d.data(), 1, b.d.size(), fp_) != b.d.size()) {
            fclose(fp_); fp_ = nullptr;
        }
    }

    void writeInit() {
        FBox ftyp;
        { size_t a=ftyp.begin("ftyp"); ftyp.str("iso5"); ftyp.u32(512);
          ftyp.str("iso5"); ftyp.str("iso6"); ftyp.str("mp41"); ftyp.str("avc1"); ftyp.str("dash"); ftyp.end(a); }
        FBox moov;
        { size_t a=moov.begin("moov");
          { size_t b=moov.beginFull("mvhd"); moov.u32(0); moov.u32(0); moov.u32(TIMESCALE); moov.u32(0);
            moov.u32(0x00010000); moov.u16(0x0100); moov.u16(0); moov.u32(0); moov.u32(0);
            for(int i=0;i<6;i++) moov.u32(0); moov.u32(2); moov.end(b); }
          { size_t b=moov.begin("trak");
            { size_t c=moov.beginFull("tkhd",0,3); moov.u32(0); moov.u32(0); moov.u32(1); moov.u32(0); moov.u32(0);
              moov.u32(0); moov.u32(0); moov.u16(0); moov.u16(0); moov.u16(0); moov.u16(0);
              for(int i=0;i<9;i++) moov.u32(0);
              moov.u32((uint32_t)width_<<16); moov.u32((uint32_t)height_<<16); moov.end(c); }
            { size_t c=moov.begin("mdia");
              { size_t d=moov.beginFull("mdhd"); moov.u32(0); moov.u32(0); moov.u32(TIMESCALE); moov.u32(0);
                moov.u16(0x55c4); moov.u16(0); moov.end(d); }
              { size_t d=moov.beginFull("hdlr"); moov.u32(0); moov.str("vide"); moov.u32(0); moov.u32(0); moov.u32(0);
                moov.str("VideoHandler"); moov.u8(0); moov.end(d); }
              { size_t d=moov.begin("minf");
                { size_t e=moov.beginFull("vmhd",0,1); moov.u16(0); moov.u16(0); moov.u16(0); moov.u16(0); moov.end(e); }
                { size_t e=moov.begin("dinf");
                  { size_t f=moov.beginFull("dref"); moov.u32(1);
                    { size_t g=moov.beginFull("url ",0,1); moov.end(g); } moov.end(f); }
                  moov.end(e); }
                { size_t e=moov.begin("stbl");
                  { size_t f=moov.beginFull("stsd"); moov.u32(1);
                    { size_t g=moov.begin("avc1");
                      moov.u8(0);moov.u8(0);moov.u8(0);moov.u8(0);moov.u8(0);moov.u8(0); moov.u16(1);
                      moov.u16(0);moov.u16(0);moov.u32(0);moov.u32(0);moov.u32(0);
                      moov.u16(width_);moov.u16(height_); moov.u32(0x00480000);moov.u32(0x00480000);
                      moov.u32(0); moov.u16(1);
                      uint8_t cn[32]={0}; moov.raw(cn,32);
                      moov.u16(0x0018); moov.u16(0xffff);
                      { size_t h=moov.begin("avcC"); moov.u8(1); moov.u8(profile_); moov.u8(compat_); moov.u8(level_);
                        moov.u8(0xff); moov.u8(0xe1); moov.u16((int)sps_.size()); moov.raw(sps_.data(),sps_.size());
                        moov.u8(1); moov.u16((int)pps_.size()); moov.raw(pps_.data(),pps_.size()); moov.end(h); }
                      moov.end(g); }
                    moov.end(f); }
                  { size_t f=moov.beginFull("stts"); moov.u32(0); moov.end(f); }
                  { size_t f=moov.beginFull("stsc"); moov.u32(0); moov.end(f); }
                  { size_t f=moov.beginFull("stsz"); moov.u32(0); moov.u32(0); moov.end(f); }
                  { size_t f=moov.beginFull("stco"); moov.u32(0); moov.end(f); }
                  moov.end(e); }
                moov.end(d); }
              moov.end(c); }
            moov.end(b); }
          { size_t b=moov.begin("mvex");
            { size_t c=moov.beginFull("trex"); moov.u32(1); moov.u32(1); moov.u32(0); moov.u32(0); moov.u32(0); moov.end(c); }
            // mehd：分片总时长。ExoPlayer 对分片 MP4 只认 sidx/mehd 里的时长，
            // mvhd 里的总时长它不拿来显示（实车表现为"总时长要读到文件尾才准"）。
            // 这里先写 0，每写一个 fragment / 关闭时和 mvhd 一起回填。
            { size_t c=moov.beginFull("mehd",0); moov.u32(0); moov.end(c); }
            moov.end(b); }
          moov.end(a); }
        put(ftyp);
        put(moov);
        // 记录 mvhd/mdhd duration 字段在文件中的绝对偏移；duration 先写 0，
        // 后续每写一个 fragment / 关闭时回填，解决播放器显示总时长为 0。
        auto typePos = [&](const char* t) -> long {
            const uint8_t* p = moov.d.data();
            for (size_t i = 0; i + 4 <= moov.d.size(); i++) {
                if (memcmp(p + i, t, 4) == 0) return (long)i;
            }
            return -1;
        };
        long mv = typePos("mvhd");
        long md = typePos("mdhd");
        long tk = typePos("tkhd");
        long me = typePos("mehd");
        long ftypSize = (long)ftyp.d.size();
        if (mv >= 0) mvhdDurOff_ = ftypSize + mv + 20;   // version0: duration at type+20
        if (md >= 0) mdhdDurOff_ = ftypSize + md + 20;
        if (tk >= 0) tkhdDurOff_ = ftypSize + tk + 24;   // type index + 24 = box + 28
        if (me >= 0) mehdDurOff_ = ftypSize + me + 8;    // mehd: version/flags 后直接是 duration
    }

    void patchDuration(uint32_t durationMs) {
        if (!fp_) return;
        long end = ftell(fp_);
        if (end < 0) return;
        fflush(fp_);
        uint8_t b[4] = { (uint8_t)(durationMs >> 24), (uint8_t)(durationMs >> 16),
                         (uint8_t)(durationMs >> 8), (uint8_t)durationMs };
        long offs[4] = { mvhdDurOff_, mdhdDurOff_, tkhdDurOff_, mehdDurOff_ };
        for (long off : offs) {
            if (off < 0 || off + 4 > end) continue;
            if (fseek(fp_, off, SEEK_SET) == 0) fwrite(b, 1, 4, fp_);
        }
        fseek(fp_, end, SEEK_SET);
    }

    void flushFragment() {
        if (!fp_ || samples_.empty()) return;
        size_t n = samples_.size();
        uint32_t fragDur = 0;
        for (Sample& s : samples_) fragDur += s.durMs;
        FBox moof;
        { size_t a=moof.begin("moof");
          { size_t b=moof.beginFull("mfhd"); moof.u32(++seq_); moof.end(b); }
          { size_t b=moof.begin("traf");
            { size_t c=moof.beginFull("tfhd",0,0x020000); moof.u32(1); moof.end(c); }
            { size_t c=moof.beginFull("tfdt",1); moof.u64(decode_); moof.end(c); }
            { size_t c=moof.beginFull("trun",0,0x000701); moof.u32((uint32_t)n);
              size_t doff=moof.d.size(); moof.u32(0);
              for(size_t k=0;k<n;k++){ Sample& s=samples_[k]; moof.u32(s.durMs); moof.u32((uint32_t)s.data.size());
                moof.u32(s.key?0x02000000u:0x01010000u); decode_+=s.durMs; }
              moof.end(c);
              uint32_t off=(uint32_t)(moof.d.size()+8);
              moof.d[doff]=off>>24; moof.d[doff+1]=off>>16; moof.d[doff+2]=off>>8; moof.d[doff+3]=off;
            }
            moof.end(b); }
          moof.end(a); }
        // sidx：让播放器能 seek。必须在 moof+mdat 之前，引用它们整体。
        // 先算好 moof+mdat 的总长度，再写 sidx（单引用）。
        {
            size_t moofSize = moof.d.size();
            size_t mdatPayload = 0;
            for (Sample& s : samples_) mdatPayload += s.data.size();
            size_t mdatSize = 8 + mdatPayload;
            uint32_t refSize = (uint32_t)(moofSize + mdatSize);
            FBox sidx;
            { size_t a2 = sidx.beginFull("sidx", 0, 0);
              sidx.u32(1);                       // reference_ID
              sidx.u32(TIMESCALE);               // timescale
              sidx.u32((uint32_t)fragStartPts_); // earliest_presentation_time
              sidx.u32(0);                       // first_offset
              sidx.u16(0);                       // reserved
              sidx.u16(1);                       // reference_count
              sidx.u32(refSize & 0x7FFFFFFFu);   // reference_type=0(media), size
              sidx.u32(fragDur);                 // subsegment_duration（按实际 PTS）
              sidx.u32(0x90000000u);             // starts_with_SAP=1, SAP_type=1
              sidx.end(a2); }
            put(sidx);
            fragStartPts_ += (int64_t)fragDur;
        }
        put(moof);
        FBox mdat; size_t a=mdat.begin("mdat");
        for (Sample& s : samples_) mdat.raw(s.data.data(), s.data.size());
        mdat.end(a);
        put(mdat);
        samples_.clear();
        if (fp_) fflush(fp_);   // 只把数据顺序刷出去（便宜），让边录边播能读到最新
        // 注意：这里**不要**再 patchDuration。
        // 每秒回文件头改 mvhd/mdhd/tkhd/mehd 四处 4 字节 = U 盘随机写（FTL 要读改整页），
        // 4 路 × 每秒一次会周期性卡住编码线程，播放表现为"几秒一顿"。
        // 时长只在分段 close() 时补一次即可（播放器按 sidx/分片即可正常播放）。
    }
};

} // namespace fmp4
