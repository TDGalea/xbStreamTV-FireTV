#include "ui.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <stdexcept>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

extern "C" {
#include "qrcodegen.h"
}

#include "log.hpp"

namespace xs::ui {

namespace {
constexpr size_t kCacheMax = 256;  // rendered strings kept as textures

// Next code point from UTF-8 (invalid bytes come out as U+FFFD).
uint32_t next_cp(const std::string &s, size_t &i) {
    auto c = static_cast<unsigned char>(s[i++]);
    if (c < 0x80) return c;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : -1;
    if (extra < 0) return 0xFFFD;
    uint32_t cp = c & (0x3F >> extra);
    for (int k = 0; k < extra; k++) {
        if (i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3F);
    }
    return cp;
}
}  // namespace

class Font {
public:
    explicit Font(const std::string &path) {
        std::ifstream f(path, std::ios::binary);
        if (!f) throw std::runtime_error("cannot open font " + path);
        data_.assign(std::istreambuf_iterator<char>(f), {});
        if (!stbtt_InitFont(&info_, reinterpret_cast<const unsigned char *>(data_.data()),
                            stbtt_GetFontOffsetForIndex(reinterpret_cast<const unsigned char *>(data_.data()), 0)))
            throw std::runtime_error("bad font " + path);
    }

    struct Bitmap {
        int w = 0, h = 0;
        std::vector<uint8_t> alpha;
    };

    // Lays out a line at pixel height `size` (cap-to-descender line box); measure_only skips raster.
    Bitmap layout(const std::string &s, int size, bool measure_only) {
        float scale = stbtt_ScaleForPixelHeight(&info_, static_cast<float>(size));
        int ascent, descent, gap;
        stbtt_GetFontVMetrics(&info_, &ascent, &descent, &gap);
        int base = static_cast<int>(std::ceil(ascent * scale));
        Bitmap bm;
        bm.h = base + static_cast<int>(std::ceil(-descent * scale)) + 1;

        std::vector<std::pair<int, float>> glyphs;  // glyph index, pen x
        float pen = 0;
        int prev = 0;
        for (size_t i = 0; i < s.size();) {
            int g = stbtt_FindGlyphIndex(&info_, static_cast<int>(next_cp(s, i)));
            if (prev) pen += scale * stbtt_GetGlyphKernAdvance(&info_, prev, g);
            glyphs.emplace_back(g, pen);
            int adv, lsb;
            stbtt_GetGlyphHMetrics(&info_, g, &adv, &lsb);
            pen += adv * scale;
            prev = g;
        }
        bm.w = static_cast<int>(std::ceil(pen)) + 2;
        if (measure_only) return bm;

        bm.alpha.assign(static_cast<size_t>(bm.w) * bm.h, 0);
        for (auto [g, x] : glyphs) {
            int x0, y0, x1, y1;
            float shift = x - std::floor(x);
            stbtt_GetGlyphBitmapBoxSubpixel(&info_, g, scale, scale, shift, 0, &x0, &y0, &x1, &y1);
            int gw = x1 - x0, gh = y1 - y0;
            if (gw <= 0 || gh <= 0) continue;
            std::vector<uint8_t> tmp(static_cast<size_t>(gw) * gh);
            stbtt_MakeGlyphBitmapSubpixel(&info_, tmp.data(), gw, gh, gw, scale, scale, shift, 0, g);
            int ox = static_cast<int>(std::floor(x)) + x0 + 1, oy = base + y0;
            for (int yy = 0; yy < gh; yy++) {
                int ty = oy + yy;
                if (ty < 0 || ty >= bm.h) continue;
                for (int xx = 0; xx < gw; xx++) {
                    int tx = ox + xx;
                    if (tx < 0 || tx >= bm.w) continue;
                    uint8_t &d = bm.alpha[static_cast<size_t>(ty) * bm.w + tx];
                    d = static_cast<uint8_t>(std::min(255, d + tmp[static_cast<size_t>(yy) * gw + xx]));
                }
            }
        }
        return bm;
    }

private:
    std::string data_;
    stbtt_fontinfo info_{};
};

Ui::Ui(SDL_Renderer *renderer, const std::vector<std::string> &font_dirs) : ren_(renderer) {
    SDL_SetRenderDrawBlendMode(ren_, SDL_BLENDMODE_BLEND);
    // The system's own UI font where available (LG Display on the TV, Amazon Ember on Fire TV), with fallbacks.
    auto load = [&](std::initializer_list<const char *> names) -> std::unique_ptr<Font> {
        for (const auto &dir : font_dirs)
            for (const char *n : names) {
                std::string path = dir + "/" + n;
                if (FILE *f = fopen(path.c_str(), "rb")) {
                    fclose(f);
                    LOGI("ui", "Font %s", path.c_str());
                    return std::make_unique<Font>(path);
                }
            }
        return nullptr;
    };
    regular_ = load({"LG_Display-Regular.ttf", "Amazon-Ember-Regular.ttf", "Roboto-Regular.ttf", "DroidSans.ttf",
                     "DejaVuSans.ttf"});
    if (!regular_) throw std::runtime_error("no usable font found");
    light_ = load({"LG_Display-Light.ttf", "Amazon-Ember-Light.ttf", "Roboto-Light.ttf"});
    bold_ = load({"MuseoSans-Bold.ttf", "Amazon-Ember-Bold.ttf", "Roboto-Bold.ttf", "DroidSans-Bold.ttf",
                  "DejaVuSans-Bold.ttf"});
}

Ui::~Ui() {
    for (auto &[key, c] : cache_) SDL_DestroyTexture(c.tex);
    for (auto &[key, t] : shapes_) SDL_DestroyTexture(t);
}

float Ui::k() const {
    float sx = 1, sy = 1;
    SDL_RenderGetScale(ren_, &sx, &sy);
    return sx > 0 ? sx : 1;
}

// Logical rect whose edges land on whole output pixels.
SDL_FRect Ui::snap(float x, float y, float w, float h) const {
    float s = k();
    float x0 = std::round(x * s), y0 = std::round(y * s), x1 = std::round((x + w) * s), y1 = std::round((y + h) * s);
    return {x0 / s, y0 / s, (x1 - x0) / s, (y1 - y0) / s};
}

void Ui::fill_px(int px, int py, int pw, int ph, Color c) {
    float s = k();
    SDL_SetRenderDrawColor(ren_, c.r, c.g, c.b, c.a);
    SDL_FRect r{px / s, py / s, pw / s, ph / s};
    SDL_RenderFillRectF(ren_, &r);
}

// Anti-aliased white coverage mask, in output pixels: a rounded rect pw x ph with corner radius pr
// or, with pt > 0, a ring pt thick around that rect (texture (pw + 2pt) x (ph + 2pt)).
SDL_Texture *Ui::shape(int pw, int ph, int pr, int pt) {
    std::string key = std::to_string(pw) + "x" + std::to_string(ph) + "r" + std::to_string(pr) + "t" + std::to_string(pt);
    if (auto it = shapes_.find(key); it != shapes_.end()) return it->second;
    if (shapes_.size() >= 96) {
        for (auto &[k2, t] : shapes_) SDL_DestroyTexture(t);
        shapes_.clear();
    }
    int W = pw + 2 * pt, H = ph + 2 * pt;
    // Signed distance to a rounded rect centred at (cx, cy) with half size (hw, hh) and radius r.
    auto sdf = [](double x, double y, double cx, double cy, double hw, double hh, double r) {
        double qx = std::abs(x - cx) - (hw - r), qy = std::abs(y - cy) - (hh - r);
        double ox = std::max(qx, 0.0), oy = std::max(qy, 0.0);
        return std::hypot(ox, oy) + std::min(std::max(qx, qy), 0.0) - r;
    };
    std::vector<uint32_t> px(static_cast<size_t>(W) * H);
    double cx = W / 2.0, cy = H / 2.0;
    double r = std::min({double(pr), pw / 2.0, ph / 2.0});
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            double fx = x + 0.5, fy = y + 0.5;
            double cov;
            if (pt == 0) {
                cov = std::clamp(0.5 - sdf(fx, fy, cx, cy, pw / 2.0, ph / 2.0, r), 0.0, 1.0);
            } else {
                double outer = std::clamp(0.5 - sdf(fx, fy, cx, cy, W / 2.0, H / 2.0, r + pt), 0.0, 1.0);
                double inner = std::clamp(0.5 - sdf(fx, fy, cx, cy, pw / 2.0, ph / 2.0, r), 0.0, 1.0);
                cov = std::max(0.0, outer - inner);
            }
            px[static_cast<size_t>(y) * W + x] = (uint32_t(std::lround(cov * 255)) << 24) | 0xFFFFFF;
        }
    SDL_Texture *t = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, W, H);
    if (!t) return nullptr;
    SDL_UpdateTexture(t, nullptr, px.data(), W * 4);
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    shapes_[key] = t;
    return t;
}

void Ui::draw_shape(SDL_Texture *t, const SDL_FRect &dst, Color c) {
    if (!t) return;
    SDL_SetTextureColorMod(t, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(t, c.a);
    SDL_RenderCopyF(ren_, t, nullptr, &dst);
}

Font &Ui::font(Weight w) {
    if (w == Weight::Light && light_) return *light_;
    if (w == Weight::Bold && bold_) return *bold_;
    return *regular_;
}

void Ui::clear(Color c) {
    SDL_SetRenderDrawColor(ren_, c.r, c.g, c.b, c.a);
    SDL_RenderClear(ren_);
}

void Ui::fill(int x, int y, int w, int h, Color c) {
    SDL_SetRenderDrawColor(ren_, c.r, c.g, c.b, c.a);
    SDL_FRect r = snap(x, y, w, h);
    SDL_RenderFillRectF(ren_, &r);
}

void Ui::outline(int x, int y, int w, int h, int t, Color c) {
    fill(x, y, w, t, c);
    fill(x, y + h - t, w, t, c);
    fill(x, y + t, t, h - 2 * t, c);
    fill(x + w - t, y + t, t, h - 2 * t, c);
}

void Ui::rounded(int x, int y, int w, int h, int r, Color c) {
    SDL_FRect d = snap(x, y, w, h);
    float sc = k();
    int pw = static_cast<int>(std::lround(d.w * sc)), ph = static_cast<int>(std::lround(d.h * sc));
    if (pw <= 0 || ph <= 0) return;
    draw_shape(shape(pw, ph, static_cast<int>(std::lround(r * sc)), 0), d, c);
}

SDL_Texture *Ui::load_image(const std::string &bytes, bool circle) {
    int w = 0, h = 0, n = 0;
    unsigned char *px = stbi_load_from_memory(reinterpret_cast<const unsigned char *>(bytes.data()),
                                              static_cast<int>(bytes.size()), &w, &h, &n, 4);
    if (!px) {
        LOGW("ui", "Image decode failed: %s", stbi_failure_reason());
        return nullptr;
    }
    std::vector<uint32_t> argb(static_cast<size_t>(w) * h);
    double cx = w / 2.0, cy = h / 2.0, r = std::min(w, h) / 2.0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const unsigned char *p = px + (static_cast<size_t>(y) * w + x) * 4;
            double a = p[3];
            if (circle) {
                double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
                a *= std::clamp(r - d + 0.5, 0.0, 1.0);
            }
            argb[static_cast<size_t>(y) * w + x] =
                (uint32_t(a) << 24) | (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
        }
    stbi_image_free(px);
    SDL_Texture *tex = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (!tex) return nullptr;
    SDL_UpdateTexture(tex, nullptr, argb.data(), w * 4);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);  // photos and logos are scaled to fit
    return tex;
}

void Ui::image(SDL_Texture *tex, int x, int y, int w, int h) {
    SDL_FRect dst = snap(x, y, w, h);
    SDL_RenderCopyF(ren_, tex, nullptr, &dst);
}

void Ui::focus_ring(int x, int y, int w, int h, int radius, int t, Color c) {
    // Ring around the box (x, y, w, h): its inner edge is the box's own rounded outline.
    SDL_FRect box = snap(x, y, w, h);
    float sc = k();
    int pw = static_cast<int>(std::lround(box.w * sc)), ph = static_cast<int>(std::lround(box.h * sc));
    int pt = std::max(1, static_cast<int>(std::lround(t * sc)));
    SDL_FRect d{box.x - pt / sc, box.y - pt / sc, box.w + 2 * pt / sc, box.h + 2 * pt / sc};
    draw_shape(shape(pw, ph, static_cast<int>(std::lround(radius * sc)), pt), d, c);
}

void Ui::spinner(int cx, int cy, int radius, double t, Color c) {
    constexpr int kDots = 12;
    int lead = static_cast<int>(t * kDots) % kDots;
    for (int i = 0; i < kDots; i++) {
        double a = 2 * M_PI * i / kDots - M_PI / 2;
        int age = (lead - i + kDots) % kDots;
        Color d = c;
        d.a = static_cast<uint8_t>(c.a * std::max(0.15, 1.0 - age / double(kDots)));
        int s = std::max(4, radius / 5);
        int px = cx + static_cast<int>(radius * std::cos(a)), py = cy + static_cast<int>(radius * std::sin(a));
        rounded(px - s / 2, py - s / 2, s, s, s / 2, d);
    }
}

Ui::Cached &Ui::render(const std::string &s, int logical_size, Weight w) {
    int size = std::max(1, static_cast<int>(std::lround(logical_size * k())));
    std::string key = std::to_string(size) + "/" + std::to_string(static_cast<int>(w)) + "/" + s;
    if (auto it = cache_.find(key); it != cache_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second.lru);
        return it->second;
    }
    if (cache_.size() >= kCacheMax) {
        auto old = cache_.find(lru_.back());
        SDL_DestroyTexture(old->second.tex);
        cache_.erase(old);
        lru_.pop_back();
    }
    Font::Bitmap bm = font(w).layout(s, size, false);
    // White glyphs with coverage as alpha; colour comes from the texture colour mod.
    std::vector<uint32_t> px(bm.alpha.size());
    for (size_t i = 0; i < px.size(); i++) px[i] = (uint32_t(bm.alpha[i]) << 24) | 0xFFFFFF;
    SDL_Texture *tex = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, bm.w, bm.h);
    SDL_UpdateTexture(tex, nullptr, px.data(), bm.w * 4);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    lru_.push_front(key);
    return cache_[key] = Cached{tex, bm.w, bm.h, lru_.begin()};
}

int Ui::measure(const std::string &s, int size, Weight w) {
    float sc = k();
    int ps = std::max(1, static_cast<int>(std::lround(size * sc)));
    return static_cast<int>(std::lround(font(w).layout(s, ps, true).w / sc));
}

int Ui::text(const std::string &s, int x, int y, int size, Color c, Weight w, Align align) {
    if (s.empty()) return 0;
    Cached &t = render(s, size, w);
    float sc = k();
    float lw = t.w / sc;  // texture is in output pixels
    float lx = x;
    if (align == Align::Center) lx -= lw / 2;
    else if (align == Align::Right) lx -= lw;
    SDL_SetTextureColorMod(t.tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(t.tex, c.a);
    SDL_FRect dst{std::round(lx * sc) / sc, std::round(y * sc) / sc, lw, t.h / sc};
    SDL_RenderCopyF(ren_, t.tex, nullptr, &dst);
    return static_cast<int>(std::lround(lw));
}

bool Ui::qr(const std::string &data, int x, int y, int size) {
    std::vector<uint8_t> code(qrcodegen_BUFFER_LEN_MAX), tmp(qrcodegen_BUFFER_LEN_MAX);
    if (!qrcodegen_encodeText(data.c_str(), tmp.data(), code.data(), qrcodegen_Ecc_MEDIUM, qrcodegen_VERSION_MIN,
                              qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true))
        return false;
    int n = qrcodegen_getSize(code.data());
    int quiet = 3;
    rounded(x, y, size, size, 16, colors::kWhite);
    // Whole output pixels per module keeps it crisp at any scale.
    float sc = k();
    int psize = static_cast<int>(size * sc);
    int module = psize / (n + 2 * quiet);
    int side = module * (n + 2 * quiet);
    int ox = static_cast<int>(std::lround(x * sc)) + (psize - side) / 2;
    int oy = static_cast<int>(std::lround(y * sc)) + (psize - side) / 2;
    for (int r = 0; r < n; r++)
        for (int c = 0; c < n; c++)
            if (qrcodegen_getModule(code.data(), c, r))
                fill_px(ox + (quiet + c) * module, oy + (quiet + r) * module, module, module, colors::kBlack);
    return true;
}

}  // namespace xs::ui
