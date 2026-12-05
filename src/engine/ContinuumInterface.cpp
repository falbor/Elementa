#include "sim/ContinuumInterface.hpp"

#include <atomic>
#include <stdexcept>
#include <utility>

namespace sim {

namespace {

inline float sampleVolume(int width, int height, std::span<const float> volume, std::span<const uint8_t> solid, int x,
                          int y, float centerValue) noexcept {
    if (x < 0 || x >= width || y < 0 || y >= height) return centerValue;
    const int idx = y * width + x;
    return solid[idx] ? centerValue : volume[idx];
}

inline void computeInterfacePlane(int width, int height, std::span<const float> volume, std::span<const uint8_t> solid,
                                  int x, int y, double &nx, double &ny, double &length, double &offset) noexcept {
    const float center = volume[y * width + x];
    const float l = sampleVolume(width, height, volume, solid, x - 1, y, center);
    const float r = sampleVolume(width, height, volume, solid, x + 1, y, center);
    const float u = sampleVolume(width, height, volume, solid, x, y - 1, center);
    const float d = sampleVolume(width, height, volume, solid, x, y + 1, center);
    auto limited = [](float a, float b) noexcept {
        return a * b > 0.0f ? std::copysign(2.0f * std::min(std::abs(a), std::abs(b)), a) : 0.0f;
    };
    nx = limited(center - l, r - center);
    ny = limited(center - u, d - center);
    if (nx == 0.0 && ny == 0.0) {
        nx = r - l;
        ny = d - u;
    }
    length = std::hypot(nx, ny);
    offset = length > 0.0 ? planeOffset(nx, ny, center) : 0.0;
}

} // namespace

void reconstructSurface(int width, int height, std::span<const float> volume, std::span<const uint8_t> solid,
                        std::span<float> distance, ThreadPool *pool) {
    if (width < 1 || height < 1 || volume.size() != static_cast<size_t>(width) * height ||
        solid.size() != volume.size() || distance.size() != volume.size())
        throw std::invalid_argument("Invalid surface reconstruction grid");

    auto runRows = [&](int rowCount, auto &&fn) {
        if (pool && rowCount >= 16)
            pool->parallelFor(0, rowCount, fn);
        else
            fn(0, rowCount);
    };

    std::atomic<bool> invalidVolume{false};
    runRows(height, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * width;
            for (int x = 0; x < width; ++x) {
                const float v = volume[row + x];
                if (!std::isfinite(v) || v < 0.0f) {
                    invalidVolume.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        }
    });
    if (invalidVolume.load(std::memory_order_relaxed)) throw std::invalid_argument("Invalid surface volume");

    runRows(height, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * width;
            for (int x = 0; x < width; ++x) {
                const int i = row + x;
                const float v = volume[i];
                if (solid[i]) {
                    distance[i] = 3.0f;
                    continue;
                }
                if (v > 0.0f && v < 1.0f) {
                    double nx = 0.0, ny = 0.0, length = 0.0, offset = 0.0;
                    computeInterfacePlane(width, height, volume, solid, x, y, nx, ny, length, offset);
                    distance[i] = length == 0.0 ? (0.5f - v) : static_cast<float>(offset / length);
                    continue;
                }

                const bool isFull = v >= 1.0f;
                float d = isFull ? -3.0f : 3.0f;
                const int sx0 = std::max(0, x - 1), sx1 = std::min(width - 1, x + 1);
                const int sy0 = std::max(0, y - 1), sy1 = std::min(height - 1, y + 1);

                // Quick neighborhood reject: interior full/empty cells need no plane computation.
                bool nearInterface = false;
                for (int sy = sy0; sy <= sy1 && !nearInterface; ++sy) {
                    const int sRow = sy * width;
                    for (int sx = sx0; sx <= sx1; ++sx) {
                        if (solid[sRow + sx]) continue;
                        const float sv = volume[sRow + sx];
                        if (isFull ? (sv < 1.0f) : (sv > 0.0f)) {
                            nearInterface = true;
                            break;
                        }
                    }
                }
                if (!nearInterface) {
                    distance[i] = d;
                    continue;
                }

                // Grid-aligned full/empty interface on 4-connected neighbors.
                if (isFull) {
                    if (x > 0 && !solid[i - 1] && volume[i - 1] <= 0.0f) d = std::max(d, -0.5f);
                    if (x + 1 < width && !solid[i + 1] && volume[i + 1] <= 0.0f) d = std::max(d, -0.5f);
                    if (y > 0 && !solid[i - width] && volume[i - width] <= 0.0f) d = std::max(d, -0.5f);
                    if (y + 1 < height && !solid[i + width] && volume[i + width] <= 0.0f) d = std::max(d, -0.5f);
                } else {
                    if (x > 0 && !solid[i - 1] && volume[i - 1] >= 1.0f) d = std::min(d, 0.5f);
                    if (x + 1 < width && !solid[i + 1] && volume[i + 1] >= 1.0f) d = std::min(d, 0.5f);
                    if (y > 0 && !solid[i - width] && volume[i - width] >= 1.0f) d = std::min(d, 0.5f);
                    if (y + 1 < height && !solid[i + width] && volume[i + width] >= 1.0f) d = std::min(d, 0.5f);
                }

                // Gather signed distance from 3x3 partial cells without write races.
                for (int sy = sy0; sy <= sy1; ++sy) {
                    const int sRow = sy * width;
                    for (int sx = sx0; sx <= sx1; ++sx) {
                        const int j = sRow + sx;
                        if (solid[j] || volume[j] <= 0.0f || volume[j] >= 1.0f) continue;
                        double nx = 0.0, ny = 0.0, length = 0.0, offset = 0.0;
                        computeInterfacePlane(width, height, volume, solid, sx, sy, nx, ny, length, offset);
                        if (length == 0.0) continue;
                        const float phi = static_cast<float>((offset - nx * (x - sx) - ny * (y - sy)) / length);
                        if ((phi < 0.0f) != isFull) continue;
                        if (std::abs(phi) < std::abs(d)) d = phi;
                    }
                }
                distance[i] = d;
            }
        }
    });
}

} // namespace sim
