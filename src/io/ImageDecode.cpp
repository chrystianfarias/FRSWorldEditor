#include "io/ImageDecode.h"

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "bcdec.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cstring>

namespace {

constexpr u32 kMaxSide = 16384;

template <class T> T At(const std::vector<u8>& b, size_t at) {
    T v{};
    if (at + sizeof(T) <= b.size()) std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

constexpr u32 FourCc(char a, char b, char c, char d) {
    return (u32)(u8)a | (u32)(u8)b << 8 | (u32)(u8)c << 16 | (u32)(u8)d << 24;
}

u32 FromRgba(const u8* p) { return (u32)p[3] << 24 | (u32)p[0] << 16 | (u32)p[1] << 8 | p[2]; }

// The channel a mask covers, as 0..255.
u32 Channel(u32 pixel, u32 mask, u32 missing) {
    if (!mask) return missing;
    u32 shift = 0;
    while (!((mask >> shift) & 1)) ++shift;
    const u32 top = mask >> shift;
    return (u32)(((u64)((pixel & mask) >> shift) * 255 + top / 2) / top);
}

enum class Block { None, Bc1, Bc2, Bc3, Bc4, Bc5, Bc7 };

bool DecodeDds(const std::vector<u8>& b, u32& width, u32& height, std::vector<u32>& bgra) {
    if (b.size() < 128) return false;
    height = At<u32>(b, 12);
    width = At<u32>(b, 16);
    if (!width || !height || width > kMaxSide || height > kMaxSide) return false;
    const u32 flags = At<u32>(b, 80), fourcc = At<u32>(b, 84);
    u32 bits = At<u32>(b, 88);
    u32 r = At<u32>(b, 92), g = At<u32>(b, 96), bl = At<u32>(b, 100), a = At<u32>(b, 104);
    size_t data = 128;
    Block block = Block::None;
    if (flags & 0x4) {
        switch (fourcc) {
            case FourCc('D', 'X', 'T', '1'): block = Block::Bc1; break;
            case FourCc('D', 'X', 'T', '2'):
            case FourCc('D', 'X', 'T', '3'): block = Block::Bc2; break;
            case FourCc('D', 'X', 'T', '4'):
            case FourCc('D', 'X', 'T', '5'): block = Block::Bc3; break;
            case FourCc('A', 'T', 'I', '1'):
            case FourCc('B', 'C', '4', 'U'): block = Block::Bc4; break;
            case FourCc('A', 'T', 'I', '2'):
            case FourCc('B', 'C', '5', 'U'): block = Block::Bc5; break;
            case FourCc('D', 'X', '1', '0'): {
                data = 148;
                const u32 format = At<u32>(b, 128);
                if (format >= 70 && format <= 72) block = Block::Bc1;
                else if (format >= 73 && format <= 75) block = Block::Bc2;
                else if (format >= 76 && format <= 78) block = Block::Bc3;
                else if (format >= 79 && format <= 80) block = Block::Bc4;
                else if (format >= 82 && format <= 83) block = Block::Bc5;
                else if (format >= 97 && format <= 99) block = Block::Bc7;
                else if (format >= 27 && format <= 29) { bits = 32; r = 0xFF; g = 0xFF00; bl = 0xFF0000; a = 0xFF000000u; }
                else if (format == 87 || format == 91) { bits = 32; bl = 0xFF; g = 0xFF00; r = 0xFF0000; a = 0xFF000000u; }
                else if (format == 88 || format == 93) { bits = 32; bl = 0xFF; g = 0xFF00; r = 0xFF0000; a = 0; }
                else return false;
                break;
            }
            default: return false;
        }
    }

    bgra.assign((size_t)width * height, 0xFF000000u);
    if (block != Block::None) {
        const size_t blockBytes = block == Block::Bc1 || block == Block::Bc4 ? 8 : 16;
        const u32 across = (width + 3) / 4, down = (height + 3) / 4;
        if (data + (size_t)across * down * blockBytes > b.size()) return false;
        for (u32 by = 0; by < down; ++by)
            for (u32 bx = 0; bx < across; ++bx) {
                const u8* from = b.data() + data + ((size_t)by * across + bx) * blockBytes;
                u8 out[64] = {};
                switch (block) {
                    case Block::Bc1: bcdec_bc1(from, out, 16); break;
                    case Block::Bc2: bcdec_bc2(from, out, 16); break;
                    case Block::Bc3: bcdec_bc3(from, out, 16); break;
                    case Block::Bc7: bcdec_bc7(from, out, 16); break;
                    case Block::Bc4: {
                        u8 one[16];
                        bcdec_bc4(from, one, 4);
                        for (int k = 0; k < 16; ++k) { out[k * 4] = out[k * 4 + 1] = out[k * 4 + 2] = one[k]; out[k * 4 + 3] = 255; }
                        break;
                    }
                    case Block::Bc5: {
                        u8 two[32];
                        bcdec_bc5(from, two, 8);
                        for (int k = 0; k < 16; ++k) { out[k * 4] = two[k * 2]; out[k * 4 + 1] = two[k * 2 + 1]; out[k * 4 + 2] = 255; out[k * 4 + 3] = 255; }
                        break;
                    }
                    default: break;
                }
                for (u32 y = 0; y < 4 && by * 4 + y < height; ++y)
                    for (u32 x = 0; x < 4 && bx * 4 + x < width; ++x)
                        bgra[(size_t)(by * 4 + y) * width + bx * 4 + x] = FromRgba(out + (y * 4 + x) * 4);
            }
        return true;
    }

    // Uncompressed: true colour or luminance, by its masks.
    const u32 bytes = bits / 8;
    if (!(bits == 8 || bits == 16 || bits == 24 || bits == 32) || data + (size_t)width * height * bytes > b.size()) return false;
    if (!r && !g && !bl) {
        if (bits != 8 || !a) return false;
    }
    const bool grey = (flags & 0x20000) != 0 || (r && !g && !bl);
    const bool alpha = (flags & 0x1) || (flags & 0x4) || (flags & 0x2);
    for (size_t k = 0; k < bgra.size(); ++k) {
        u32 pixel = 0;
        std::memcpy(&pixel, b.data() + data + k * bytes, bytes);
        const u32 red = Channel(pixel, r, 255);
        const u32 green = grey ? red : Channel(pixel, g, 255), blue = grey ? red : Channel(pixel, bl, 255);
        bgra[k] = Channel(pixel, alpha ? a : 0, 255) << 24 | red << 16 | green << 8 | blue;
    }
    return true;
}

bool DecodeTga(const std::vector<u8>& b, u32& width, u32& height, std::vector<u32>& bgra) {
    if (b.size() < 18) return false;
    const u8 idLength = b[0], mapType = b[1], type = b[2];
    width = At<u16>(b, 12);
    height = At<u16>(b, 14);
    const u32 bits = b[16];
    const bool topDown = (b[17] & 0x20) != 0, grey = type == 3 || type == 11, packed = type == 10 || type == 11;
    if (mapType != 0 || !(type == 2 || type == 3 || type == 10 || type == 11) || !width || !height || width > kMaxSide || height > kMaxSide) return false;
    if (grey ? bits != 8 : (bits != 24 && bits != 32)) return false;
    const size_t bytes = bits / 8;
    size_t at = 18 + (size_t)idLength;
    std::vector<u32> pixels((size_t)width * height);
    const auto pixel = [&](u32& out) {
        if (at + bytes > b.size()) return false;
        const u8* p = b.data() + at;
        out = grey ? (0xFF000000u | (u32)p[0] * 0x010101u)
                   : ((bytes == 4 ? (u32)p[3] : 255u) << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0]);
        at += bytes;
        return true;
    };
    for (size_t k = 0; k < pixels.size();) {
        if (!packed) { if (!pixel(pixels[k++])) return false; continue; }
        if (at >= b.size()) return false;
        const u8 head = b[at++];
        const size_t run = (size_t)(head & 0x7F) + 1;
        if (k + run > pixels.size()) return false;
        if (head & 0x80) {
            u32 value;
            if (!pixel(value)) return false;
            std::fill_n(pixels.begin() + (std::ptrdiff_t)k, run, value);
        } else {
            for (size_t n = 0; n < run; ++n) if (!pixel(pixels[k + n])) return false;
        }
        k += run;
    }
    bgra.resize(pixels.size());
    for (u32 y = 0; y < height; ++y)
        std::memcpy(bgra.data() + (size_t)y * width, pixels.data() + (size_t)(topDown ? y : height - 1 - y) * width,
                    (size_t)width * 4);
    return true;
}

bool DecodeWic(const std::vector<u8>& b, u32& width, u32& height, std::vector<u32>& bgra) {
    IWICImagingFactory* factory = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return false;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    bool ok = false;
    if (SUCCEEDED(factory->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromMemory((BYTE*)b.data(), (DWORD)b.size())) &&
        SUCCEEDED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeCustom))) {
        UINT w = 0, h = 0;
        if (SUCCEEDED(converter->GetSize(&w, &h)) && w && h && w <= kMaxSide && h <= kMaxSide) {
            bgra.resize((size_t)w * h);
            if (SUCCEEDED(converter->CopyPixels(nullptr, w * 4, (UINT)(bgra.size() * 4), (BYTE*)bgra.data()))) {
                width = w;
                height = h;
                ok = true;
            }
        }
    }
    if (converter) converter->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (stream) stream->Release();
    factory->Release();
    return ok;
}

} // namespace

bool DecodeImage(const std::vector<u8>& bytes, u32& width, u32& height, std::vector<u32>& bgra) {
    width = height = 0;
    bgra.clear();
    if (bytes.size() < 16) return false;
    if (std::memcmp(bytes.data(), "DDS ", 4) == 0) return DecodeDds(bytes, width, height, bgra);
    // TGA has no mark of its own, so it is tried once nothing else took it.
    return DecodeWic(bytes, width, height, bgra) || DecodeTga(bytes, width, height, bgra);
}

void FitTexture(std::vector<u32>& bgra, u32& width, u32& height, u32 limit) {
    const auto fit = [&](u32 size) {
        u32 best = 8;
        for (u32 p = 8; p <= limit; p *= 2)
            if ((p > size ? p - size : size - p) < (best > size ? best - size : size - best)) best = p;
        return best;
    };
    const u32 toWidth = fit(width), toHeight = fit(height);
    if (toWidth == width && toHeight == height) return;

    // One axis at a time, each new pixel the average of what it covers;
    // between two source pixels when it covers less than one.
    const auto axis = [](const std::vector<u32>& in, u32 w, u32 h, u32 to) {   // along x, and transposed
        std::vector<u32> out((size_t)to * h);
        const float step = (float)w / (float)to;
        for (u32 x = 0; x < to; ++x) {
            float from = (float)x * step, until = from + step;
            if (step < 1.0f) {
                const float middle = (from + until) * 0.5f;
                from = std::max(0.0f, middle - 0.5f);
                until = std::min((float)w, middle + 0.5f);
            }
            const u32 first = std::min((u32)from, w - 1), last = std::min((u32)std::max(until - 1e-4f, 0.0f), w - 1);
            for (u32 y = 0; y < h; ++y) {
                float sum[4] = {}, weight = 0.0f;
                for (u32 k = first; k <= last; ++k) {
                    const float part = std::min(until, (float)k + 1.0f) - std::max(from, (float)k);
                    const u32 pixel = in[(size_t)y * w + k];
                    for (int c = 0; c < 4; ++c) sum[c] += part * (float)((pixel >> (8 * c)) & 0xFF);
                    weight += part;
                }
                u32 pixel = 0;
                for (int c = 0; c < 4; ++c)
                    pixel |= (u32)std::clamp(sum[c] / std::max(weight, 1e-6f) + 0.5f, 0.0f, 255.0f) << (8 * c);
                out[(size_t)x * h + y] = pixel;
            }
        }
        return out;
    };
    bgra = axis(axis(bgra, width, height, toWidth), height, toWidth, toHeight);
    width = toWidth;
    height = toHeight;
}
