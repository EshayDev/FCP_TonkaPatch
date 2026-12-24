#include "hooks/cursor_image.hpp"

#include <cmath>
#include <cstring>

#include <algorithm>
#include <fstream>
#include <span>

namespace hooks::cursor_image {
    namespace {
        using Bytes = std::vector<std::uint8_t>;
        using View  = std::span<const std::uint8_t>;
        struct InvalidAsset {};
        void require(bool valid) {
            if (!valid)
                throw InvalidAsset {};
        }
        auto u32(const std::uint8_t *p) -> std::uint32_t {
            std::uint32_t value;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }

        // Primal FAT2 compression type 2: skip the variable-length prefix,
        // then expand LZ4 sequences. The movie ends in an unencoded tail.
        auto unpack(View src, unsigned size) -> Bytes {
            Bytes out;
            out.reserve(size);
            auto pop = [&]() -> unsigned {
                require(!src.empty());
                auto value = src.front();
                src        = src.subspan(1);
                return value;
            };
            while (pop() & 128) {
            }
            auto length = [&](unsigned n) {
                if (n == 15) {
                    unsigned extra;
                    do {
                        extra = pop();
                        n += extra;
                    } while (extra == 255);
                }
                return n;
            };
            while (!src.empty()) {
                if (src.size() == size - out.size()) {
                    out.insert(out.end(), src.begin(), src.end());
                    break;
                }
                auto token    = pop();
                auto literals = length(token >> 4);
                require(literals <= src.size() && literals <= size - out.size());
                out.insert(out.end(), src.begin(), src.begin() + literals);
                src = src.subspan(literals);
                if (src.empty())
                    break;
                unsigned distance = pop();
                distance += pop() << 8;
                auto count = length(token & 15) + 4;
                require(distance && distance <= out.size() && count <= size - out.size());
                while (count--)
                    out.push_back(out[out.size() - distance]);
            }
            require(out.size() == size);
            return out;
        }

        // Fire UI resource IDs, in texture order followed by MouseCursor.feu.
        constexpr std::array<std::uint64_t, 12> ids {0x9cfb9746e03db15e, // cursor_pointer
                                                     0xa7eaaebe8d55cf92,
                                                     0xa7eaaebe8945cf92,
                                                     0xa7eaaebe88f5cf92,
                                                     0xa7eaaebe8a25cf92, // grab4..1
                                                     0xb79e24552cf6615e,
                                                     0xb79e245523a7d15e, // TX_fire_03, TX_fire_18
                                                     0x1891e92d88269491,
                                                     0x1891e92d8af69491,
                                                     0x1891e92d8b469491,
                                                     0x1891e92d8f569491, // fire_1..4
                                                     0xe7acd40bddb1da4e};
        using Assets = std::array<Bytes, ids.size()>;
        void read_archive(const std::filesystem::path &base, Assets &assets) {
            std::ifstream                fat(base.wstring() + L".fat", std::ios::binary);
            std::ifstream                dat(base.wstring() + L".dat", std::ios::binary);
            std::array<std::uint32_t, 6> header {};
            require(fat.read(reinterpret_cast<char *>(header.data()), sizeof header) &&
                    header[0] == 0x46415432 && header[1] == 9 && header[4] == 0 &&
                    header[5] <= 1000000);
            for (unsigned i = 0; i < header[5]; ++i) {
                std::array<std::uint32_t, 5> e {};
                require(!!fat.read(reinterpret_cast<char *>(e.data()), sizeof e));
                auto id = (std::uint64_t {e[0]} << 32) | e[1];
                auto it = std::find(ids.begin(), ids.end(), id);
                if (it == ids.end())
                    continue;
                auto &asset = assets[it - ids.begin()];
                if (!asset.empty())
                    continue;
                auto packed = e[4] & 0x3fffffff, size = e[2] >> 2;
                require(packed && packed <= 65536 && size <= 65536 && !(e[2] & 1));
                dat.seekg((std::int64_t {e[3]} << 2) | (e[4] >> 30));
                asset.resize(packed);
                require(!!dat.read(reinterpret_cast<char *>(asset.data()), packed));
                if (e[2] & 2)
                    asset = unpack(asset, size);
            }
        }

        auto rgb565(unsigned color) -> std::array<unsigned, 3> {
            const unsigned r = (color >> 11) & 31;
            const unsigned g = (color >> 5) & 63;
            const unsigned b = color & 31;
            return {(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)};
        }

        constexpr unsigned widths[]  = {128, 64, 64, 64, 64, 128, 128, 128, 128, 128, 128};
        constexpr unsigned heights[] = {128, 64, 64, 64, 64, 128, 256, 128, 128, 128, 128};
        auto decode(View xbt, unsigned width, unsigned height) -> std::vector<std::uint32_t> {
            require(xbt.size() == 164 + width * height && u32(xbt.data()) == 0x00584254 &&
                    u32(xbt.data() + 8) == 36 && u32(xbt.data() + 36) == 0x20534444 &&
                    u32(xbt.data() + 48) == height && u32(xbt.data() + 52) == width &&
                    u32(xbt.data() + 120) == 0x35545844);
            std::vector<std::uint32_t> pixels(width * height);
            const auto                *block = xbt.data() + 164;
            for (unsigned by = 0; by < height; by += 4) {
                for (unsigned bx = 0; bx < width; bx += 4, block += 16) {
                    std::array<unsigned, 8> alpha {block[0], block[1]};
                    const unsigned          steps = alpha[0] > alpha[1] ? 7 : 5;
                    for (unsigned i = 1; i < steps; ++i) {
                        alpha[i + 1] = ((steps - i) * alpha[0] + i * alpha[1]) / steps;
                    }
                    if (steps == 5) {
                        alpha[6] = 0;
                        alpha[7] = 255;
                    }
                    std::array<std::array<unsigned, 3>, 4> colors {
                        rgb565(block[8] | (block[9] << 8)),
                        rgb565(block[10] | (block[11] << 8))};
                    for (unsigned c = 0; c < 3; ++c) {
                        colors[2][c] = (2 * colors[0][c] + colors[1][c]) / 3;
                        colors[3][c] = (colors[0][c] + 2 * colors[1][c]) / 3;
                    }
                    std::uint64_t alpha_bits = 0;
                    for (unsigned i = 0; i < 6; ++i) {
                        alpha_bits |= std::uint64_t {block[2 + i]} << (8 * i);
                    }
                    auto color_bits = u32(block + 12);
                    for (unsigned i = 0; i < 16; ++i, alpha_bits >>= 3, color_bits >>= 2) {
                        const unsigned a   = alpha[alpha_bits & 7];
                        const auto    &rgb = colors[color_bits & 3];
                        pixels[(by + i / 4) * width + bx + i % 4] =
                            (a << 24) | ((rgb[0] * a / 255) << 16) | ((rgb[1] * a / 255) << 8) |
                            (rgb[2] * a / 255);
                    }
                }
            }

            return pixels;
        }
        // Fire uses the SWF MATRIX bit layout (signed 16.16 linear part, twip translations).
        void matrix(View bytes, Image::Layer &layer, bool has_color = false) {
            unsigned bit  = 0;
            auto     read = [&](unsigned count, bool sign = false) {
                require(count <= 24 && bit + count <= bytes.size() * 8);
                int value = 0;
                for (unsigned i = 0; i < count; ++i, ++bit)
                    value = value * 2 + ((bytes[bit / 8] >> (7 - bit % 8)) & 1);
                if (sign && count && value >= (1 << (count - 1)))
                    value -= 1 << count;
                return value;
            };
            auto pair = [&](float &x, float &y, float scale) {
                auto n = read(5);
                x      = static_cast<float>(read(n, true)) / scale;
                y      = static_cast<float>(read(n, true)) / scale;
            };
            layer.a = layer.d = 1;
            layer.b = layer.c = 0;
            if (read(1))
                pair(layer.a, layer.d, 65536);
            if (read(1))
                pair(layer.b, layer.c, 65536);
            pair(layer.x, layer.y, 20);
            layer.opacity = 1;
            if (has_color) {
                bit = (bit + 7) & ~7u;
                read(1); // additive RGB terms only brighten the white glow
                require(read(1) == 1);
                auto n = read(4);
                bit += 3 * n;
                layer.opacity = std::clamp(static_cast<float>(read(n, true)) / 256, 0.f, 1.f);
            }
        }

        // Sprite 43 has three persistent layers: glow, rotated kindling and flame.
        // Sprite 38/40 wrap centered shapes with an extra (64,64) translation.
        void read_fire(View movie, Image &image) {
            require(movie.size() == 6274 && u32(movie.data()) == 0x08464555 &&
                    u32(movie.data() + 1579) == 0x001c002b &&
                    u32(movie.data() + 2367) == 0x000d002c);
            auto                        stream = movie.subspan(1583, 778);
            std::array<Image::Layer, 3> layers {};
            unsigned                    tick = 0;
            while (stream.size() >= 2) {
                unsigned header = stream[0] + 256u * stream[1];
                unsigned tag = header >> 6, length = header & 63;
                require(length + 2 <= stream.size());
                auto data = stream.subspan(2, length);
                stream    = stream.subspan(2 + length);
                if (!tag)
                    break;
                if (tag == 1) {
                    require(tick < image.fire.size() && layers[0].texture && layers[1].texture &&
                            layers[2].texture);
                    image.fire[tick++] = layers;
                    continue;
                }
                if (tag == 28) {
                    require(length == 2 && data[0] == 4);
                    layers[2] = {};
                    continue;
                }
                require(tag == 26 && length >= 5 && (data[0] & 4));
                unsigned depth = data[1] + 256u * data[2];
                require(depth == 1 || depth == 3 || depth == 4);
                auto &layer = layers[depth == 1 ? 0 : depth - 2];
                if (data[0] & 2) {
                    unsigned symbol = data[3] + 256u * data[4];
                    switch (symbol) {
                        case 35:
                            layer.texture = 5;
                            break;
                        case 36:
                            layer.texture = 6;
                            break;
                        case 38:
                            layer.texture = 7;
                            break;
                        case 40:
                            layer.texture = 8;
                            break;
                        case 41:
                            layer.texture = 9;
                            break;
                        case 42:
                            layer.texture = 10;
                            break;
                        default:
                            throw InvalidAsset {};
                    }
                }
                matrix(data.subspan(data[0] & 2 ? 5 : 3), layer, (data[0] & 8) != 0);
                if (layer.texture == 6) {
                    // Shape 36 uses a rotated bitmap fill in twips.
                    matrix(movie.subspan(1277), layer);
                    layer.a /= 20;
                    layer.b /= 20;
                    layer.c /= 20;
                    layer.d /= 20;
                } else if (layer.texture >= 9) {
                    layer.x -= 64;
                    layer.y -= 64;
                }
            }
            require(tick == image.fire.size());
        }

        using Pixel = std::array<float, 4>;
        auto sample(const Image &image, unsigned texture, float x, float y) -> Pixel {
            int   w = widths[texture], h = heights[texture];
            Pixel result {};
            if (x < 0 || y < 0 || x >= static_cast<float>(w) || y >= static_cast<float>(h))
                return result;
            x        = std::max(0.f, x - .5f);
            y        = std::max(0.f, y - .5f);
            int   ix = static_cast<int>(x), iy = static_cast<int>(y);
            float fx = x - static_cast<float>(ix), fy = y - static_cast<float>(iy);
            for (int j = 0; j < 2; ++j)
                for (int i = 0; i < 2; ++i) {
                    auto  pixel  = image.textures[texture][std::min(iy + j, h - 1) * w +
                                                           std::min(ix + i, w - 1)];
                    float weight = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                    for (auto &v : result) {
                        v += static_cast<float>(pixel & 255) * weight;
                        pixel >>= 8;
                    }
                }
            return result;
        }

        auto fire_pixel(const Image &image, unsigned tick, float x, float y) -> Pixel {
            Pixel result {};
            for (auto &layer : image.fire[tick]) {
                auto t = layer.texture;
                if (!t)
                    continue;
                float det = layer.a * layer.d - layer.b * layer.c;
                if (std::abs(det) < .00001f)
                    continue;
                float dx = (x + 10.65f) / .28f - layer.x, dy = (y + 40.15f) / .28f - layer.y;
                float u   = (dx * layer.d - dy * layer.c) / det;
                float v   = (dy * layer.a - dx * layer.b) / det;
                auto  src = sample(image, t, u, v);
                for (auto &channel : src)
                    channel *= layer.opacity;
                for (unsigned i = 0; i < 4; ++i)
                    result[i] = src[i] + result[i] * (1 - src[3] / 255);
            }
            return result;
        }
    } // namespace

    auto load(const std::filesystem::path &data_directory) -> std::optional<Image> {
        try {
            Assets assets;
            read_archive(data_directory / "patch", assets);
            read_archive(data_directory / "common", assets);
            Image image;
            read_fire(assets.back(), image);
            for (unsigned i = 0; i < image.textures.size(); ++i)
                image.textures[i] = decode(assets[i], widths[i], heights[i]);
            return image;
        } catch (const InvalidAsset &) {
            return std::nullopt;
        }
    }

    auto frame(State state, unsigned elapsed_ms) -> unsigned {
        auto tick = static_cast<unsigned>(std::uint64_t {elapsed_ms} * 30 / 1000);
        if (state == State::grab)
            return 1 + std::min(tick, 4u);
        if (state == State::wait)
            return 6 + tick % 28;
        return 0;
    }
    auto create(const Image &image, int size, unsigned index) -> HCURSOR {
        if (size < 16 || size > 256 || index >= frame_count)
            return nullptr;
        // Sprite 44: pointer, five grab placements, then the looping fire.
        constexpr unsigned texture[] = {0, 1, 1, 2, 3, 4};
        constexpr int      rise[]    = {0, 0, 2, 3, 4, 5};
        constexpr float    alpha[]   = {256, 128, 179, 205, 243, 256};
        bool               wait      = index >= 6;
        int                hot_x     = MulDiv(wait ? 32 : index ? 8 : 0, size, 32);
        int                hot_y     = MulDiv(wait ? 32 : rise[index], size, 32);
        float              scale     = 32.f / static_cast<float>(size);
        if (wait)
            size = size * 2;
        const int  stride = ((size + 15) / 16) * 2;
        Bytes      mask_bits(stride * size);
        BITMAPINFO info {};
        info.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth       = size;
        info.bmiHeader.biHeight      = -size;
        info.bmiHeader.biPlanes      = 1;
        info.bmiHeader.biBitCount    = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void      *bits              = nullptr;
        const auto color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (color == nullptr) {
            return nullptr;
        }
        auto *pixels = static_cast<std::uint32_t *>(bits);

        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                float px = (static_cast<float>(x) + .5f) * scale,
                      py = (static_cast<float>(y) + .5f) * scale;
                auto  color_sample =
                    wait
                        ? fire_pixel(image,
                                     index - 6,
                                     px - static_cast<float>(hot_x) * scale,
                                     py - static_cast<float>(hot_y) * scale)
                        : sample(image, texture[index], px * (index ? 2 : 4), py * (index ? 2 : 4));
                float         opacity = wait ? 1.f : alpha[index] / 256;
                std::uint32_t pixel   = 0;
                for (unsigned i = 0; i < 4; ++i)
                    pixel |=
                        static_cast<std::uint32_t>(std::min(255.f, color_sample[i] * opacity + .5f))
                        << (8 * i);
                pixels[y * size + x] = pixel;
                if (!(pixel >> 24))
                    mask_bits[y * stride + x / 8] |= static_cast<std::uint8_t>(0x80 >> (x % 8));
            }
        const auto mask   = CreateBitmap(size, size, 1, 1, mask_bits.data());
        HCURSOR    cursor = nullptr;
        if (mask != nullptr) {
            ICONINFO icon {FALSE, static_cast<DWORD>(hot_x), static_cast<DWORD>(hot_y), mask, color};
            cursor = static_cast<HCURSOR>(CreateIconIndirect(&icon));
            DeleteObject(mask);
        }
        DeleteObject(color);
        return cursor;
    }
} // namespace hooks::cursor_image
