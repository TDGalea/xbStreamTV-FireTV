#include "h264_sps.hpp"

#include <stdexcept>

namespace xs::h264 {

namespace {

struct Reader {
    std::vector<uint8_t> rbsp;
    size_t pos = 0;  // bit position
    unsigned bit() {
        if (pos >= rbsp.size() * 8) throw std::out_of_range("SPS truncated");
        unsigned b = (rbsp[pos / 8] >> (7 - pos % 8)) & 1;
        pos++;
        return b;
    }
};

struct Writer {
    std::vector<uint8_t> out;
    int used = 8;  // bits used in the last byte
    void bit(unsigned b) {
        if (used == 8) {
            out.push_back(0);
            used = 0;
        }
        if (b) out.back() |= 0x80 >> used;
        used++;
    }
    void bits(uint32_t v, int n) {
        for (int i = n - 1; i >= 0; i--) bit((v >> i) & 1);
    }
    void ue(uint32_t v) {
        uint32_t x = v + 1;
        int len = 0;
        while ((x >> len) > 1) len++;
        bits(0, len);
        bits(x, len + 1);
    }
};

// Reads syntax elements and copies them to the writer as it goes.
struct Copier {
    Reader r;
    Writer w;
    uint32_t u(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; i++) v = (v << 1) | r.bit();
        w.bits(v, n);
        return v;
    }
    uint32_t ue() {
        int zeros = 0;
        while (!r.bit()) zeros++;
        uint32_t v = 1;
        for (int i = 0; i < zeros; i++) v = (v << 1) | r.bit();
        v -= 1;
        w.ue(v);
        return v;
    }
    int32_t se() {
        uint32_t k = ue();
        return k & 1 ? static_cast<int32_t>((k + 1) / 2) : -static_cast<int32_t>(k / 2);
    }
    void hrd() {
        uint32_t cnt = ue();
        u(4);
        u(4);
        for (uint32_t i = 0; i <= cnt; i++) {
            ue();
            ue();
            u(1);
        }
        u(5);
        u(5);
        u(5);
        u(5);
    }
};

}  // namespace

std::vector<uint8_t> low_latency_sps(const uint8_t *nal, size_t size) {
    if (size < 4 || (nal[0] & 0x1f) != 7) return {};
    Copier c;
    // Strip emulation prevention bytes (00 00 03 -> 00 00).
    for (size_t i = 1, zeros = 0; i < size; i++) {
        if (zeros >= 2 && nal[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = nal[i] == 0 ? zeros + 1 : 0;
        c.r.rbsp.push_back(nal[i]);
    }
    try {
        uint32_t profile = c.u(8);
        c.u(8);  // constraint flags
        c.u(8);  // level
        c.ue();  // seq_parameter_set_id
        switch (profile) {
            case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138:
            case 139: case 134: case 135: {
                uint32_t chroma = c.ue();
                if (chroma == 3) c.u(1);
                c.ue();
                c.ue();
                c.u(1);
                if (c.u(1)) {  // seq_scaling_matrix_present
                    for (int i = 0; i < (chroma != 3 ? 8 : 12); i++)
                        if (c.u(1)) {
                            int n = i < 6 ? 16 : 64, last = 8, next = 8;
                            for (int j = 0; j < n; j++) {
                                if (next != 0) next = (last + c.se() + 256) % 256;
                                last = next == 0 ? last : next;
                            }
                        }
                }
                break;
            }
            default:
                break;
        }
        c.ue();  // log2_max_frame_num_minus4
        uint32_t poc = c.ue();
        if (poc == 0) {
            c.ue();
        } else if (poc == 1) {
            c.u(1);
            c.se();
            c.se();
            uint32_t n = c.ue();
            for (uint32_t i = 0; i < n; i++) c.se();
        }
        uint32_t refs = c.ue();  // max_num_ref_frames
        c.u(1);
        c.ue();
        c.ue();
        if (!c.u(1)) c.u(1);  // frame_mbs_only, else mb_adaptive_frame_field
        c.u(1);               // direct_8x8_inference
        if (c.u(1)) {         // frame_cropping
            c.ue();
            c.ue();
            c.ue();
            c.ue();
        }
        // VUI: copy everything before the bitstream restriction, then write our own.
        bool vui = c.r.bit();
        c.w.bit(1);
        if (vui) {
            if (c.u(1) && c.u(8) == 255) c.u(32);  // aspect ratio (+ SAR)
            if (c.u(1)) c.u(1);                    // overscan
            if (c.u(1)) {                          // video signal type
                c.u(4);
                if (c.u(1)) c.u(24);
            }
            if (c.u(1)) {  // chroma location
                c.ue();
                c.ue();
            }
            if (c.u(1)) {  // timing
                c.u(32);
                c.u(32);
                c.u(1);
            }
            bool nal_hrd = c.u(1);
            if (nal_hrd) c.hrd();
            bool vcl_hrd = c.u(1);
            if (vcl_hrd) c.hrd();
            if (nal_hrd || vcl_hrd) c.u(1);
            c.u(1);  // pic_struct_present
            // The old bitstream restriction (if any) is dropped; the rest of the RBSP is trailing bits.
        } else {
            c.w.bits(0, 9);  // no aspect, overscan, signal type, chroma loc, timing, HRDs, pic_struct
        }
        Writer &w = c.w;
        w.bit(1);   // bitstream_restriction_flag
        w.bit(1);   // motion_vectors_over_pic_boundaries
        w.ue(2);    // max_bytes_per_pic_denom
        w.ue(1);    // max_bits_per_mb_denom
        w.ue(16);   // log2_max_mv_length_horizontal
        w.ue(16);   // log2_max_mv_length_vertical
        w.ue(0);    // max_num_reorder_frames
        w.ue(refs ? refs : 1);  // max_dec_frame_buffering
        w.bit(1);   // rbsp_stop_one_bit, then zero padding
        while (w.used != 8) w.bit(0);
    } catch (const std::exception &) {
        return {};
    }
    // Header byte, then the RBSP with emulation prevention put back.
    std::vector<uint8_t> out{nal[0]};
    int zeros = 0;
    for (uint8_t b : c.w.out) {
        if (zeros >= 2 && b <= 3) {
            out.push_back(3);
            zeros = 0;
        }
        out.push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

}  // namespace xs::h264
