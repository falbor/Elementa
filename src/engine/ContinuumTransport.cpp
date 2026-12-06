#include "sim/ContinuumTransport.hpp"
#include "sim/ContinuumInterface.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

namespace sim {

namespace {

constexpr uint32_t buildPhaseMask(bool wantLiquid, bool wantGas, bool includeAir) noexcept {
    uint32_t mask = 0;
    for (size_t id = 0; id < kMaterialCount; ++id) {
        const auto phase = kMaterialTable[id].phase;
        if (kMaterialTable[id].id == MaterialId::Air && !includeAir) continue;
        if ((wantLiquid && phase == PhaseState::Liquid) || (wantGas && phase == PhaseState::EmptyGas))
            mask |= (1u << id);
    }
    return mask;
}

inline constexpr uint32_t kLiquidMask = buildPhaseMask(true, false, false);
inline constexpr uint32_t kGasMask = buildPhaseMask(false, true, true);
inline constexpr uint32_t kSpeciesMask = buildPhaseMask(true, true, false);
inline constexpr uint32_t kFluidMask = buildPhaseMask(true, true, true);

constexpr int kChunkCount = 32;
constexpr int kChunkPad = 8;

} // namespace

bool ContinuumTransport::isSpecies(MaterialId species) noexcept {
    const auto id = static_cast<size_t>(species);
    if (id >= kMaterialCount || species == MaterialId::Air) return false;
    const auto phase = kMaterialTable[id].phase;
    return phase == PhaseState::Liquid || phase == PhaseState::EmptyGas;
}

ContinuumTransport::ContinuumTransport(int width, int height, ThreadPool *pool)
    : m_width(width), m_height(height), m_pool(pool) {
    if (width < 1 || height < 1 || width > 4096 || height > 4096)
        throw std::invalid_argument("Invalid continuum grid dimensions");
    const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
    m_next.resize(n);
    m_weights.resize(n);
    m_nextHeat.resize(n);
    m_nextAge.resize(n);
    m_visual.resize(n);
    m_gasU.resize(static_cast<size_t>(width + 1) * static_cast<size_t>(height));
    m_gasV.resize(static_cast<size_t>(height + 1) * static_cast<size_t>(width));
    for (size_t id = 0; id < kMaterialCount; ++id) {
        m_amount[id].resize(n);
        m_heat[id].resize(n);
        m_age[id].resize(n);
    }
}

size_t ContinuumTransport::checkedSpecies(MaterialId species) const {
    if (static_cast<size_t>(species) >= kMaterialCount) throw std::invalid_argument("Invalid material species");
    return static_cast<size_t>(species);
}

size_t ContinuumTransport::checkedCell(int x, int y) const {
    if (x < 0 || y < 0 || x >= m_width || y >= m_height) throw std::out_of_range("Continuum cell");
    return static_cast<size_t>(y) * static_cast<size_t>(m_width) + static_cast<size_t>(x);
}

void ContinuumTransport::updateVisualCell(size_t i) noexcept {
    const uint32_t mask = m_activeMask & kSpeciesMask;
    if (!mask) {
        m_visual[i] = {};
        return;
    }
    float r = 0.0f, g = 0.0f, b = 0.0f;
    float weight = 0.0f, liquid = 0.0f, gas = 0.0f;
    for (uint32_t m = mask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        const float amount = m_amount[id][i];
        if (amount == 0.0f) continue;
        const auto &material = kMaterialTable[id];
        const bool isLiquid = material.phase == PhaseState::Liquid;
        if (isLiquid)
            liquid += amount;
        else
            gas += amount;
        const float optical = amount * (isLiquid ? 1.0f : 0.6f);
        weight += optical;
        r += optical * (static_cast<float>(material.baseR) * (1.0f / 255.0f));
        g += optical * (static_cast<float>(material.baseG) * (1.0f / 255.0f));
        b += optical * (static_cast<float>(material.baseB) * (1.0f / 255.0f));
    }
    if (weight <= 0.0f) {
        m_visual[i] = {};
        return;
    }
    const float clampedLiq = std::clamp(liquid, 0.0f, 1.0f);
    const float alpha = gas > 0.0f ? (1.0f - (1.0f - clampedLiq) * std::exp(-gas * 0.65f)) : clampedLiq;
    const float scale = alpha / weight;
    m_visual[i] = {r * scale, g * scale, b * scale, alpha};
}

std::array<float, 4> ContinuumTransport::visualAt(int x, int y) const {
    return m_visual[checkedCell(x, y)];
}

void ContinuumTransport::refreshVisual() {
    const uint32_t mask = m_activeMask & kSpeciesMask;
    if (!mask) {
        if (m_pool && m_height >= 16) {
            m_pool->parallelFor(0, m_height, [&](int y0, int y1) {
                std::fill(m_visual.begin() + static_cast<size_t>(y0) * m_width,
                          m_visual.begin() + static_cast<size_t>(y1) * m_width, std::array<float, 4>{});
            });
        } else {
            std::fill(m_visual.begin(), m_visual.end(), std::array<float, 4>{});
        }
        return;
    }

    std::array<size_t, kMaterialCount> speciesIds{};
    std::array<const float *, kMaterialCount> amounts{};
    std::array<float, kMaterialCount> baseR{}, baseG{}, baseB{}, optScale{};
    std::array<uint8_t, kMaterialCount> isLiquid{};
    size_t sCount = 0;
    for (uint32_t m = mask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        speciesIds[sCount] = id;
        amounts[sCount] = m_amount[id].data();
        const auto &mat = kMaterialTable[id];
        const bool liq = mat.phase == PhaseState::Liquid;
        isLiquid[sCount] = liq ? 1u : 0u;
        optScale[sCount] = liq ? 1.0f : 0.6f;
        baseR[sCount] = static_cast<float>(mat.baseR) * (1.0f / 255.0f);
        baseG[sCount] = static_cast<float>(mat.baseG) * (1.0f / 255.0f);
        baseB[sCount] = static_cast<float>(mat.baseB) * (1.0f / 255.0f);
        ++sCount;
    }

    auto processRows = [&](int y0, int y1) {
        const size_t begin = static_cast<size_t>(y0) * m_width;
        const size_t end = static_cast<size_t>(y1) * m_width;
        for (size_t i = begin; i < end; ++i) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            float weight = 0.0f, liquid = 0.0f, gas = 0.0f;
            for (size_t s = 0; s < sCount; ++s) {
                const float val = amounts[s][i];
                if (val == 0.0f) continue;
                if (isLiquid[s])
                    liquid += val;
                else
                    gas += val;
                const float optical = val * optScale[s];
                weight += optical;
                r += optical * baseR[s];
                g += optical * baseG[s];
                b += optical * baseB[s];
            }
            if (weight <= 0.0f) {
                m_visual[i] = {};
            } else {
                const float clampedLiq = std::clamp(liquid, 0.0f, 1.0f);
                const float alpha = gas > 0.0f ? (1.0f - (1.0f - clampedLiq) * std::exp(-gas * 0.65f)) : clampedLiq;
                const float scale = alpha / weight;
                m_visual[i] = {r * scale, g * scale, b * scale, alpha};
            }
        }
    };

    if (m_pool && m_height >= 16)
        m_pool->parallelFor(0, m_height, processRows);
    else
        processRows(0, m_height);
}

void ContinuumTransport::clear() noexcept {
    for (uint32_t m = m_activeMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        std::fill(m_amount[id].begin(), m_amount[id].end(), 0.0f);
        std::fill(m_heat[id].begin(), m_heat[id].end(), 0.0f);
        if (m_hasAgeMask & (1u << id)) std::fill(m_age[id].begin(), m_age[id].end(), 0.0f);
    }
    if (m_activeMask & kSpeciesMask) std::fill(m_visual.begin(), m_visual.end(), std::array<float, 4>{});
    m_activeMask = 0;
    m_hasAgeMask = 0;
}

void ContinuumTransport::clearCell(int x, int y) {
    const auto i = checkedCell(x, y);
    for (uint32_t m = m_activeMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        m_amount[id][i] = 0.0f;
        m_heat[id][i] = 0.0f;
        m_age[id][i] = 0.0f;
    }
    m_visual[i] = {};
}

void ContinuumTransport::swapCells(int ax, int ay, int bx, int by) {
    const auto a = checkedCell(ax, ay), b = checkedCell(bx, by);
    for (uint32_t m = m_activeMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        std::swap(m_amount[id][a], m_amount[id][b]);
        std::swap(m_heat[id][a], m_heat[id][b]);
        std::swap(m_age[id][a], m_age[id][b]);
    }
    std::swap(m_visual[a], m_visual[b]);
}

void ContinuumTransport::set(MaterialId species, int x, int y, float value) {
    setState(species, x, y, value, getMaterial(species).defaultTempK,
             species == MaterialId::Smoke || species == MaterialId::Steam ? 350.0f : 0.0f);
}

void ContinuumTransport::setState(MaterialId species, int x, int y, float value, float temp, float life) {
    if (!std::isfinite(value) || value < 0.0f) throw std::invalid_argument("Invalid continuum amount");
    if (!std::isfinite(temp) || temp <= 0.0f || !std::isfinite(life) || life < 0.0f)
        throw std::invalid_argument("Invalid continuum thermodynamic state");
    const auto id = checkedSpecies(species), i = checkedCell(x, y);
    m_amount[id][i] = value;
    m_heat[id][i] = value * temp;
    m_age[id][i] = value * life;
    if (value > 0.0f) {
        m_activeMask |= (1u << id);
        if (life > 0.0f) m_hasAgeMask |= (1u << id);
    }
    if (isSpecies(species)) updateVisualCell(i);
}

float ContinuumTransport::temperature(MaterialId species, int x, int y) const {
    const auto id = checkedSpecies(species), i = checkedCell(x, y);
    return m_amount[id][i] > 0.0f ? m_heat[id][i] / m_amount[id][i] : getMaterial(species).defaultTempK;
}

float ContinuumTransport::lifetime(MaterialId species, int x, int y) const {
    const auto id = checkedSpecies(species), i = checkedCell(x, y);
    return m_amount[id][i] > 0.0f ? m_age[id][i] / m_amount[id][i] : 0.0f;
}

void ContinuumTransport::setLifetime(MaterialId species, int x, int y, float remaining) {
    if (!std::isfinite(remaining) || remaining < 0.0f) throw std::invalid_argument("Invalid lifetime");
    const auto id = checkedSpecies(species), i = checkedCell(x, y);
    const float q = m_amount[id][i];
    m_age[id][i] = q * remaining;
    if (q > 0.0f && remaining > 0.0f) m_hasAgeMask |= (1u << id);
}

double ContinuumTransport::thermalEnergy(MaterialId species) const {
    const size_t id = checkedSpecies(species);
    if (!(m_activeMask & (1u << id))) return 0.0;
    double energy = 0.0;
    for (float heat : m_heat[id])
        energy += heat;
    return energy * getMaterial(species).heatCapacity;
}

void ContinuumTransport::synchronizeTemperature(std::span<const float> temp) {
    if (temp.size() != m_next.size()) throw std::invalid_argument("Invalid temperature field");
    auto runRows = [&](int count, auto &&fn) {
        if (m_pool && count >= 16)
            m_pool->parallelFor(0, count, fn);
        else
            fn(0, count);
    };
    std::atomic<int> badCell{std::numeric_limits<int>::max()};
    runRows(m_height, [&](int y0, int y1) {
        const size_t begin = static_cast<size_t>(y0) * m_width;
        const size_t end = static_cast<size_t>(y1) * m_width;
        for (size_t i = begin; i < end; ++i) {
            if (!std::isfinite(temp[i]) || temp[i] <= 0.0f) {
                int prev = badCell.load(std::memory_order_relaxed);
                while (static_cast<int>(i) < prev &&
                       !badCell.compare_exchange_weak(prev, static_cast<int>(i), std::memory_order_relaxed)) {
                }
                return;
            }
        }
    });
    const int bad = badCell.load(std::memory_order_relaxed);
    if (bad < static_cast<int>(temp.size()))
        throw std::invalid_argument("Invalid temperature at cell " + std::to_string(bad) + ": " +
                                    std::to_string(temp[bad]));

    if (!m_activeMask) return;
    std::array<size_t, kMaterialCount> ids{};
    size_t activeCount = 0;
    for (uint32_t m = m_activeMask; m; m &= m - 1)
        ids[activeCount++] = static_cast<size_t>(std::countr_zero(m));

    runRows(m_height, [&](int y0, int y1) {
        const size_t begin = static_cast<size_t>(y0) * m_width;
        const size_t end = static_cast<size_t>(y1) * m_width;
        for (size_t k = 0; k < activeCount; ++k) {
            const size_t id = ids[k];
            const float *__restrict amt = m_amount[id].data();
            float *__restrict heat = m_heat[id].data();
            const float *__restrict tp = temp.data();
            for (size_t i = begin; i < end; ++i)
                heat[i] = amt[i] * tp[i];
        }
    });
}

void ContinuumTransport::age(MaterialId species, float elapsed, bool removeExpired) {
    if (!std::isfinite(elapsed) || elapsed < 0.0f) throw std::invalid_argument("Invalid age step");
    const auto id = checkedSpecies(species);
    if (!(m_activeMask & (1u << id))) return;

    float *__restrict amt = m_amount[id].data();
    float *__restrict ageBuf = m_age[id].data();
    float *__restrict heatBuf = m_heat[id].data();
    std::atomic<bool> anyAlive{false};
    std::atomic<bool> anyExpired{false};

    auto runChunk = [&](int y0, int y1) {
        const size_t begin = static_cast<size_t>(y0) * m_width;
        const size_t end = static_cast<size_t>(y1) * m_width;
        bool localAlive = false;
        bool localExpired = false;
        for (size_t i = begin; i < end; ++i) {
            const float q = amt[i];
            if (q == 0.0f) continue;
            const float nextAge = std::max(0.0f, ageBuf[i] - q * elapsed);
            ageBuf[i] = nextAge;
            if (removeExpired && nextAge == 0.0f) {
                amt[i] = 0.0f;
                heatBuf[i] = 0.0f;
                localExpired = true;
            } else {
                localAlive = true;
            }
        }
        if (localAlive) anyAlive.store(true, std::memory_order_relaxed);
        if (localExpired) anyExpired.store(true, std::memory_order_relaxed);
    };

    if (m_pool && m_height >= 16)
        m_pool->parallelFor(0, m_height, runChunk);
    else
        runChunk(0, m_height);

    if (removeExpired) {
        if (!anyAlive.load(std::memory_order_relaxed)) {
            m_activeMask &= ~(1u << id);
            m_hasAgeMask &= ~(1u << id);
        }
        if (anyExpired.load(std::memory_order_relaxed) && isSpecies(species)) refreshVisual();
    }
}

void ContinuumTransport::convert(MaterialId from, MaterialId to, int x, int y) {
    convertAmount(from, to, x, y, amount(from, x, y));
}

void ContinuumTransport::convertAmount(MaterialId from, MaterialId to, int x, int y, float requested) {
    if (!std::isfinite(requested) || requested < 0.0f) throw std::invalid_argument("Invalid reaction amount");
    const auto a = checkedSpecies(from), b = checkedSpecies(to), i = checkedCell(x, y);
    if (a == b) return;
    const float convertedAmount = std::min(requested, m_amount[a][i]);
    if (convertedAmount == 0.0f) return;
    m_activeMask |= (1u << b);
    const float fraction = convertedAmount / m_amount[a][i];
    const float heat = m_heat[a][i] * fraction;
    m_amount[b][i] += convertedAmount;
    m_amount[a][i] -= convertedAmount;
    // Preserve thermal energy, including different species heat capacities.
    m_heat[b][i] += heat * (getMaterial(from).heatCapacity / getMaterial(to).heatCapacity);
    m_heat[a][i] -= heat;
    const float newLife = to == MaterialId::Smoke || to == MaterialId::Steam ? 350.0f
                          : to == MaterialId::Fire                           ? 28.0f
                          : to == MaterialId::Spark                          ? 14.0f
                          : to == MaterialId::Plasma                         ? 45.0f
                          : to == MaterialId::Acid                           ? 100.0f
                                                                             : 0.0f;
    m_age[b][i] += convertedAmount * newLife;
    m_age[a][i] *= 1.0f - fraction;
    if (newLife > 0.0f || (m_hasAgeMask & (1u << a))) m_hasAgeMask |= (1u << b);
    if (isSpecies(from) || isSpecies(to)) updateVisualCell(i);
}

float ContinuumTransport::amount(MaterialId species, int x, int y) const {
    return m_amount[checkedSpecies(species)][checkedCell(x, y)];
}

std::span<const float> ContinuumTransport::field(MaterialId species) const {
    return m_amount[checkedSpecies(species)];
}

double ContinuumTransport::total(MaterialId species) const {
    const size_t id = checkedSpecies(species);
    if (!(m_activeMask & (1u << id))) return 0.0;
    double result = 0.0;
    for (float value : m_amount[id])
        result += value;
    return result;
}

void ContinuumTransport::separateLiquids(std::span<const float> gx, std::span<const float> gy,
                                         std::span<const uint8_t> solid, float dt) {
    if (gx.size() != m_next.size() || gy.size() != m_next.size() || solid.size() != m_next.size() ||
        !std::isfinite(dt) || dt < 0.0f || dt > 1.0f)
        throw std::invalid_argument("Invalid separation fields");
    auto runRows = [&](int count, auto &&fn) {
        if (m_pool && count >= 16)
            m_pool->parallelFor(0, count, fn);
        else
            fn(0, count);
    };
    std::atomic<bool> invalidGrav{false};
    runRows(m_height, [&](int y0, int y1) {
        const size_t begin = static_cast<size_t>(y0) * m_width;
        const size_t end = static_cast<size_t>(y1) * m_width;
        for (size_t i = begin; i < end; ++i) {
            if (!std::isfinite(gx[i]) || !std::isfinite(gy[i]) || std::abs(gx[i]) > 1.0f || std::abs(gy[i]) > 1.0f) {
                invalidGrav.store(true, std::memory_order_relaxed);
                return;
            }
        }
    });
    if (invalidGrav.load(std::memory_order_relaxed)) throw std::invalid_argument("Invalid separation gravity");

    const uint32_t liquidMask = m_activeMask & kLiquidMask;
    if (!liquidMask || (liquidMask & (liquidMask - 1)) == 0) return;

    std::array<size_t, kMaterialCount> liquids{};
    size_t liquidCount = 0;
    for (uint32_t m = liquidMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        if (std::any_of(m_amount[id].begin(), m_amount[id].end(), [](float q) { return q > 0.0f; }))
            liquids[liquidCount++] = id;
        else
            m_activeMask &= ~(1u << id);
    }
    if (liquidCount < 2) return;

    struct Pair {
        size_t heavy, light;
        float rate;
    };
    std::array<Pair, kMaterialCount * kMaterialCount> pairs{};
    size_t pairCount = 0;
    for (size_t hi = 0; hi < liquidCount; ++hi)
        for (size_t li = 0; li < liquidCount; ++li) {
            const size_t heavy = liquids[hi], light = liquids[li];
            const float contrast =
                (kMaterialTable[heavy].density - kMaterialTable[light].density) / kMaterialTable[heavy].density;
            if (contrast > 0.03f) pairs[pairCount++] = {heavy, light, 0.2f * dt * contrast};
        }
    if (pairCount == 0) return;

    auto exchangeFace = [&](int a, int b, float gravity) noexcept {
        if (solid[a] || solid[b] || gravity == 0.0f) return;
        const int top = gravity > 0.0f ? a : b, bottom = gravity > 0.0f ? b : a;
        const float absGrav = std::abs(gravity);
        for (size_t p = 0; p < pairCount; ++p) {
            const size_t heavy = pairs[p].heavy, light = pairs[p].light;
            const float h = m_amount[heavy][top], l = m_amount[light][bottom];
            if (!(h > 0.0f && l > 0.0f)) continue;
            const float q = std::min(h, l) * (pairs[p].rate * absGrav);
            if (!(q > 0.0f)) continue;
            // Equal opposing volume fluxes leave each cell's total fill unchanged.
            const float heatH = m_heat[heavy][top] * (q / h), heatL = m_heat[light][bottom] * (q / l);
            const float ageH = m_age[heavy][top] * (q / h), ageL = m_age[light][bottom] * (q / l);
            m_amount[heavy][top] -= q;
            m_amount[heavy][bottom] += q;
            m_amount[light][bottom] -= q;
            m_amount[light][top] += q;
            m_heat[heavy][top] -= heatH;
            m_heat[heavy][bottom] += heatH;
            m_heat[light][bottom] -= heatL;
            m_heat[light][top] += heatL;
            m_age[heavy][top] -= ageH;
            m_age[heavy][bottom] += ageH;
            m_age[light][bottom] -= ageL;
            m_age[light][top] += ageL;
        }
    };

    // Checkerboard sweeps allow lock-free parallel exchange without write races.
    for (int parity = 0; parity < 2; ++parity) {
        runRows(m_height, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const int row = y * m_width;
                for (int x = parity; x + 1 < m_width; x += 2) {
                    const int i = row + x;
                    exchangeFace(i, i + 1, 0.5f * (gx[i] + gx[i + 1]));
                }
            }
        });
    }
    for (int parity = 0; parity < 2; ++parity) {
        const int rowPairs = (m_height - parity) / 2;
        if (rowPairs <= 0) continue;
        runRows(rowPairs, [&](int p0, int p1) {
            for (int p = p0; p < p1; ++p) {
                const int y = parity + p * 2;
                const int row = y * m_width;
                for (int x = 0; x < m_width; ++x) {
                    const int i = row + x;
                    exchangeFace(i, i + m_width, 0.5f * (gy[i] + gy[i + m_width]));
                }
            }
        });
    }
}

void ContinuumTransport::diffuseGases(std::span<const uint8_t> solid, float dt, float diffusivity) {
    if (solid.size() != m_next.size() || !std::isfinite(dt) || dt < 0.0f || dt > 1.0f || !std::isfinite(diffusivity) ||
        diffusivity < 0.0f || diffusivity > 0.125f)
        throw std::invalid_argument("Invalid gas diffusion parameters");

    const uint32_t gasMask = m_activeMask & kGasMask;
    if (!gasMask || dt == 0.0f || diffusivity == 0.0f) return;

    const float rate = dt * diffusivity;
    const int W = m_width, H = m_height;
    auto runRows = [&](int count, auto &&fn) {
        if (m_pool && count >= 16)
            m_pool->parallelFor(0, count, fn);
        else
            fn(0, count);
    };

    for (uint32_t m = gasMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        auto &amounts = m_amount[id];
        if (std::none_of(amounts.begin(), amounts.end(), [](float q) { return q > 0.0f; })) {
            m_activeMask &= ~(1u << id);
            continue;
        }
        const bool hasAge = (m_hasAgeMask & (1u << id)) != 0;
        const float *__restrict srcAmt = amounts.data();
        const float *__restrict srcHeat = m_heat[id].data();
        const float *__restrict srcAge = m_age[id].data();
        const uint8_t *__restrict solidPtr = solid.data();
        float *__restrict dstAmt = m_next.data();
        float *__restrict dstHeat = m_nextHeat.data();
        float *__restrict dstAge = m_nextAge.data();

        // Gather 4-neighbor face fluxes in the exact row-major order (up, left, right, down)
        // for zero write races and bit-identical results to the serial scatter.
        runRows(H, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const int row = y * W;
                for (int x = 0; x < W; ++x) {
                    const int i = row + x;
                    float aOut = srcAmt[i];
                    float hOut = srcHeat[i];
                    float gOut = hasAge ? srcAge[i] : 0.0f;
                    if (!solidPtr[i]) {
                        auto couple = [&](int n) noexcept {
                            if (solidPtr[n]) return;
                            const float diff = srcAmt[n] - srcAmt[i];
                            const float q = rate * std::abs(diff);
                            if (q == 0.0f) return;
                            const bool fromNeighbor = (diff >= 0.0f);
                            const int source = fromNeighbor ? n : i;
                            const float fraction = q / srcAmt[source];
                            const float heat = srcHeat[source] * fraction;
                            const float dir = fromNeighbor ? 1.0f : -1.0f;
                            aOut += dir * q;
                            hOut += dir * heat;
                            if (hasAge) gOut += dir * (srcAge[source] * fraction);
                        };
                        if (y > 0) couple(i - W);
                        if (x > 0) couple(i - 1);
                        if (x + 1 < W) couple(i + 1);
                        if (y + 1 < H) couple(i + W);
                    }
                    dstAmt[i] = aOut;
                    dstHeat[i] = hOut;
                    if (hasAge) dstAge[i] = gOut;
                }
            }
        });
        amounts.swap(m_next);
        m_heat[id].swap(m_nextHeat);
        if (hasAge) m_age[id].swap(m_nextAge);
    }
}

void ContinuumTransport::advectLiquids(std::span<const float> u, std::span<const float> v,
                                       std::span<const uint8_t> solid, float dt, bool closed) {
    const int W = m_width, H = m_height, N = W * H;
    if (u.size() != static_cast<size_t>(H) * (W + 1) || v.size() != static_cast<size_t>(H + 1) * W ||
        solid.size() != static_cast<size_t>(N) || !std::isfinite(dt) || dt < 0.0f)
        throw std::invalid_argument("Invalid liquid transport fields");

    auto runRows = [&](int count, auto &&fn) {
        if (m_pool && count >= 16)
            m_pool->parallelFor(0, count, fn);
        else
            fn(0, count);
    };

    const int chunks = (m_pool && H >= kChunkCount) ? kChunkCount : 1;
    std::array<float, kChunkCount * kChunkPad> chunkMaxSpeed{};
    std::array<float, kChunkCount * kChunkPad> chunkMaxRate{};
    std::atomic<bool> nonFinite{false};

    auto scanVel = [&](int c0, int c1) {
        for (int c = c0; c < c1; ++c) {
            const int y0 = (c * H) / chunks;
            const int y1 = ((c + 1) * H) / chunks;
            float maxSpd = 0.0f;
            float maxRt = 0.0f;
            for (int y = y0; y < y1; ++y) {
                const float *uRow = u.data() + static_cast<size_t>(y) * (W + 1);
                for (int x = 0; x <= W; ++x) {
                    const float s = uRow[x];
                    if (!std::isfinite(s)) {
                        nonFinite.store(true, std::memory_order_relaxed);
                        return;
                    }
                    maxSpd = std::max(maxSpd, std::abs(s));
                }
                const float *vRow = v.data() + static_cast<size_t>(y) * W;
                const float *vNext = vRow + W;
                for (int x = 0; x < W; ++x) {
                    const float sv = vRow[x];
                    if (!std::isfinite(sv)) {
                        nonFinite.store(true, std::memory_order_relaxed);
                        return;
                    }
                    maxSpd = std::max(maxSpd, std::abs(sv));
                    if (solid[y * W + x]) continue;
                    const float l = -uRow[x], r = uRow[x + 1];
                    const float a = -sv, b = vNext[x];
                    const float out = std::max(0.0f, l) + std::max(0.0f, r) + std::max(0.0f, a) + std::max(0.0f, b);
                    maxRt = std::max(maxRt, out);
                }
            }
            if (c == chunks - 1) {
                const float *vLast = v.data() + static_cast<size_t>(H) * W;
                for (int x = 0; x < W; ++x) {
                    if (!std::isfinite(vLast[x])) {
                        nonFinite.store(true, std::memory_order_relaxed);
                        return;
                    }
                    maxSpd = std::max(maxSpd, std::abs(vLast[x]));
                }
            }
            chunkMaxSpeed[c * kChunkPad] = maxSpd;
            chunkMaxRate[c * kChunkPad] = maxRt;
        }
    };
    if (chunks > 1)
        m_pool->parallelFor(0, chunks, scanVel);
    else
        scanVel(0, chunks);

    if (nonFinite.load(std::memory_order_relaxed)) throw std::invalid_argument("Non-finite liquid velocity");

    float maximum = 0.0f, maximumRate = 0.0f;
    for (int c = 0; c < chunks; ++c) {
        maximum = std::max(maximum, chunkMaxSpeed[c * kChunkPad]);
        maximumRate = std::max(maximumRate, chunkMaxRate[c * kChunkPad]);
    }

    // CFL constrains the volume swept out of each donor. Receiver
    // capacity is enforced conservatively below, including converging
    // streams; a separate incoming CFL unnecessarily subdivides them.
    const double required = std::ceil(static_cast<double>(maximumRate) * dt / 0.9);
    if (required > 4096.0) throw std::invalid_argument("Liquid step requires too many substeps");
    if (maximum == 0.0f || dt == 0.0f) return;

    const uint32_t liquidMask = m_activeMask & kLiquidMask;
    if (!liquidMask) return;

    std::array<size_t, kMaterialCount> species{};
    std::array<const float *, kMaterialCount> speciesSrc{};
    size_t speciesCount = 0;
    for (uint32_t m = liquidMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        species[speciesCount] = id;
        speciesSrc[speciesCount] = m_amount[id].data();
        ++speciesCount;
    }

    const int steps = std::max(1, static_cast<int>(required));
    const float h = dt / static_cast<float>(steps);

    std::array<int, kChunkCount * kChunkPad> cMinX{}, cMaxX{}, cMinY{}, cMaxY{};
    std::array<uint32_t, kChunkCount * kChunkPad> cPresentMask{};
    auto scanBbox = [&](int c0, int c1) {
        for (int c = c0; c < c1; ++c) {
            const int y0 = (c * H) / chunks;
            const int y1 = ((c + 1) * H) / chunks;
            int lx0 = W, lx1 = -1, ly0 = H, ly1 = -1;
            uint32_t lmask = 0;
            for (size_t s = 0; s < speciesCount; ++s) {
                const float *__restrict amt = speciesSrc[s];
                bool seen = false;
                for (int y = y0; y < y1; ++y) {
                    const int row = y * W;
                    for (int x = 0; x < W; ++x) {
                        if (amt[row + x] <= 0.0f) continue;
                        seen = true;
                        lx0 = std::min(lx0, x);
                        lx1 = std::max(lx1, x);
                        ly0 = std::min(ly0, y);
                        ly1 = std::max(ly1, y);
                    }
                }
                if (seen) lmask |= (1u << s);
            }
            cMinX[c * kChunkPad] = lx0;
            cMaxX[c * kChunkPad] = lx1;
            cMinY[c * kChunkPad] = ly0;
            cMaxY[c * kChunkPad] = ly1;
            cPresentMask[c * kChunkPad] = lmask;
        }
    };
    if (chunks > 1)
        m_pool->parallelFor(0, chunks, scanBbox);
    else
        scanBbox(0, chunks);

    int minX = W, minY = H, maxX = -1, maxY = -1;
    uint32_t presentMask = 0;
    for (int c = 0; c < chunks; ++c) {
        minX = std::min(minX, cMinX[c * kChunkPad]);
        maxX = std::max(maxX, cMaxX[c * kChunkPad]);
        minY = std::min(minY, cMinY[c * kChunkPad]);
        maxY = std::max(maxY, cMaxY[c * kChunkPad]);
        presentMask |= cPresentMask[c * kChunkPad];
    }
    size_t activeCount = 0;
    for (size_t s = 0; s < speciesCount; ++s) {
        if (presentMask & (1u << s)) {
            species[activeCount] = species[s];
            speciesSrc[activeCount] = speciesSrc[s];
            ++activeCount;
        } else {
            m_activeMask &= ~(1u << species[s]);
        }
    }
    if (activeCount == 0 || maxX < minX || maxY < minY) return;

    // A face flux moves at most one cell per substep, including arbitrarily
    // small tails. This bound skips empty space without thresholding any mass.
    minX = std::max(0, minX - steps - 1);
    maxX = std::min(W - 1, maxX + steps + 1);
    minY = std::max(0, minY - steps - 1);
    maxY = std::min(H - 1, maxY + steps + 1);

    auto &[fluxes, rowFluxesX, rowFluxesY, rowXOffset, rowYOffset, fill, interfaceOffset, outgoing, outgoingFraction,
           transferFraction, incomingHead, nextFlux, outHead, nextOut, parent, root, search, touched, pending, gathered,
           marked] = m_liquid;
    // Grid size is immutable. Reuse both cell scratch storage and growing
    // face/adjacency lists instead of reallocating them at every physics tick.
    if (fill.size() != static_cast<size_t>(N)) {
        fill.resize(N);
        marked.assign(N, 0);
        for (auto *buffer : {&interfaceOffset, &outgoing, &outgoingFraction})
            buffer->resize(N);
        for (auto *buffer : {&incomingHead, &outHead, &parent, &root})
            buffer->resize(N);
        rowFluxesX.resize(H);
        rowFluxesY.resize(H + 1);
        rowXOffset.resize(H + 1);
        rowYOffset.resize(H + 2);
    }

    const int haloY0 = std::max(0, minY - 1), haloY1 = std::min(H - 1, maxY + 1);
    const int haloX0 = std::max(0, minX - 1), haloX1 = std::min(W - 1, maxX + 1);

    // Piecewise-linear geometric reconstruction (PLIC). The occupied region
    // lies on the denser side of the interface. A shared volume flux transports every
    // liquid component and its thermal/age moments in the same proportion.
    for (int step = 0; step < steps; ++step) {
        const int haloRows = haloY1 - haloY0 + 1;
        if (activeCount == 1) {
            const float *__restrict src0 = speciesSrc[0];
            const int copyCount = haloX1 - haloX0 + 1;
            runRows(haloRows, [&](int r0, int r1) {
                for (int r = r0; r < r1; ++r) {
                    const int offset = (haloY0 + r) * W + haloX0;
                    std::memcpy(fill.data() + offset, src0 + offset, static_cast<size_t>(copyCount) * sizeof(float));
                }
            });
        } else {
            runRows(haloRows, [&](int r0, int r1) {
                for (int r = r0; r < r1; ++r) {
                    const int y = haloY0 + r;
                    const int row = y * W;
                    for (int x = haloX0; x <= haloX1; ++x) {
                        const int i = row + x;
                        float sum = 0.0f;
                        for (size_t s = 0; s < activeCount; ++s)
                            sum += speciesSrc[s][i];
                        fill[i] = sum;
                    }
                }
            });
        }

        auto sample = [&](int x, int y, int center) noexcept {
            if (x < 0 || y < 0 || x >= W || y >= H || solid[y * W + x]) return fill[center];
            return fill[y * W + x];
        };

        // Reconstruct each interface once in parallel across rows.
        const int boxRows = maxY - minY + 1;
        runRows(boxRows, [&](int r0, int r1) {
            for (int r = r0; r < r1; ++r) {
                const int y = minY + r;
                const int row = y * W;
                for (int x = minX; x <= maxX; ++x) {
                    const int i = row + x;
                    float gx = 0.0f, gy = 0.0f;
                    const float f = fill[i];
                    if (f > 0.0f && f < 1.0f) {
                        const float l = sample(x - 1, y, i), ri = sample(x + 1, y, i);
                        const float up = sample(x, y - 1, i), dn = sample(x, y + 1, i);
                        gx = ri - l;
                        gy = dn - up;
                        auto limited = [](float a, float b) noexcept {
                            return a * b > 0.0f ? std::copysign(2.0f * std::min(std::abs(a), std::abs(b)), a) : 0.0f;
                        };
                        const float nx = limited(f - l, ri - f);
                        const float ny = limited(f - up, dn - f);
                        if (nx != 0.0f || ny != 0.0f) {
                            gx = nx;
                            gy = ny;
                        }
                        // A 3x3 weighted gradient reduces angular bias on curved
                        // interfaces. Retain exact fractional strips so a flat
                        // rectangle does not acquire rounded corners in translation.
                        const bool verticalStrip =
                            ny == 0.0f && nx != 0.0f && (std::abs(up - f) < 1e-6f || std::abs(dn - f) < 1e-6f);
                        const bool horizontalStrip =
                            nx == 0.0f && ny != 0.0f && (std::abs(l - f) < 1e-6f || std::abs(ri - f) < 1e-6f);
                        if (!verticalStrip && !horizontalStrip) {
                            gx = (sample(x + 1, y - 1, i) + 2.0f * ri + sample(x + 1, y + 1, i) -
                                  sample(x - 1, y - 1, i) - 2.0f * l - sample(x - 1, y + 1, i)) *
                                 0.25f;
                            gy = (sample(x - 1, y + 1, i) + 2.0f * dn + sample(x + 1, y + 1, i) -
                                  sample(x - 1, y - 1, i) - 2.0f * up - sample(x + 1, y - 1, i)) *
                                 0.25f;
                        }
                        interfaceOffset[i] = planeOffset(gx, gy, f);
                    }
                    m_next[i] = gx;
                    m_nextHeat[i] = gy;
                }
            }
        });

        auto emitFace = [&](std::vector<LiquidFlux> &outVec, int a, int b, float speed, int axis) {
            if ((a < 0 || b < 0) && closed) return;
            if ((a >= 0 && solid[a]) || (b >= 0 && solid[b])) return;
            const int source = speed >= 0.0f ? a : b, target = speed >= 0.0f ? b : a;
            if (source < 0 || fill[source] <= 0.0f) return;
            const float gx = m_next[source], gy = m_nextHeat[source];
            const float q = std::min(1.0f, fill[source]), courant = std::abs(speed) * h;
            float volume = courant * q;
            if (std::max(std::abs(gx), std::abs(gy)) > 1e-6f) {
                const double offset = interfaceOffset[source];
                const double center = (speed >= 0.0f ? 1.0 : -1.0) * (1.0 - courant) * 0.5;
                const int sx = source % W, sy = source / W;
                // Sample the swept strip at its transverse midpoint in time.
                const double transverse = axis == 0 ? 0.5 * (v[sy * W + sx] + v[(sy + 1) * W + sx])
                                                    : 0.5 * (u[sy * (W + 1) + sx] + u[sy * (W + 1) + sx + 1]);
                const double localOffset =
                    offset - center * (axis == 0 ? gx : gy) + 0.5 * h * transverse * (axis == 0 ? gy : gx);
                volume = static_cast<float>(
                    courant * planeFraction(gx, gy, localOffset, axis == 0 ? courant : 1.0, axis == 1 ? courant : 1.0));
            }
            if (volume > 0.0f) outVec.push_back({source, target, volume});
        };

        runRows(boxRows, [&](int r0, int r1) {
            for (int r = r0; r < r1; ++r) {
                const int y = minY + r;
                auto &vec = rowFluxesX[y];
                vec.clear();
                for (int x = minX; x <= maxX + 1; ++x)
                    emitFace(vec, x > 0 ? y * W + x - 1 : -1, x < W ? y * W + x : -1, u[y * (W + 1) + x], 0);
            }
        });
        const int yFaceRows = maxY - minY + 2;
        runRows(yFaceRows, [&](int r0, int r1) {
            for (int r = r0; r < r1; ++r) {
                const int y = minY + r;
                auto &vec = rowFluxesY[y];
                vec.clear();
                for (int x = minX; x <= maxX; ++x)
                    emitFace(vec, y > 0 ? (y - 1) * W + x : -1, y < H ? y * W + x : -1, v[y * W + x], 1);
            }
        });

        int totalFluxes = 0;
        for (int y = minY; y <= maxY; ++y) {
            rowXOffset[y] = totalFluxes;
            totalFluxes += static_cast<int>(rowFluxesX[y].size());
        }
        for (int y = minY; y <= maxY + 1; ++y) {
            rowYOffset[y] = totalFluxes;
            totalFluxes += static_cast<int>(rowFluxesY[y].size());
        }

        fluxes.resize(static_cast<size_t>(totalFluxes));
        if (totalFluxes == 0) continue;

        runRows(boxRows, [&](int r0, int r1) {
            for (int r = r0; r < r1; ++r) {
                const int y = minY + r;
                if (!rowFluxesX[y].empty())
                    std::copy(rowFluxesX[y].begin(), rowFluxesX[y].end(), fluxes.begin() + rowXOffset[y]);
            }
        });
        runRows(yFaceRows, [&](int r0, int r1) {
            for (int r = r0; r < r1; ++r) {
                const int y = minY + r;
                if (!rowFluxesY[y].empty())
                    std::copy(rowFluxesY[y].begin(), rowFluxesY[y].end(), fluxes.begin() + rowYOffset[y]);
            }
        });

        touched.clear();
        for (const auto &f : fluxes) {
            if (!marked[f.source]) {
                marked[f.source] = 1;
                touched.push_back(f.source);
                outgoing[f.source] = 0.0;
            }
            if (f.target >= 0 && !marked[f.target]) {
                marked[f.target] = 1;
                touched.push_back(f.target);
                outgoing[f.target] = 0.0;
            }
            outgoing[f.source] += f.amount;
        }

        auto &future = outgoingFraction;
        runRows(static_cast<int>(touched.size()), [&](int t0, int t1) {
            for (int idx = t0; idx < t1; ++idx) {
                const int i = touched[idx];
                incomingHead[i] = -1;
                future[i] = fill[i];
                marked[i] = 0;
            }
        });

        nextFlux.resize(fluxes.size());
        for (size_t k = 0; k < fluxes.size(); ++k) {
            auto &f = fluxes[k];
            // Leave roundoff room when several faces empty the same donor;
            // every transferred amount is still added to its recipient.
            const float available = fill[f.source] * (1.0f - 1e-6f);
            if (outgoing[f.source] > available) f.amount *= available / outgoing[f.source];
            future[f.source] -= f.amount;
            if (f.target >= 0) {
                future[f.target] += f.amount;
                nextFlux[k] = incomingHead[f.target];
                incomingHead[f.target] = static_cast<int>(k);
            } else {
                nextFlux[k] = -1;
            }
        }

        auto capacity = [&](int i) noexcept { return std::max(1.0, static_cast<double>(fill[i])); };
        bool anyExcess = false;
        for (int i : touched) {
            if (future[i] > capacity(i) + 2e-6) {
                anyExcess = true;
                break;
            }
        }

        if (anyExcess) {
            // Residual-network push/relabel routes excess to spare capacity.
            // Distance labels prevent corrections circulating around full pools.
            nextOut.resize(fluxes.size());
            runRows(static_cast<int>(touched.size()), [&](int t0, int t1) {
                for (int idx = t0; idx < t1; ++idx)
                    outHead[touched[idx]] = -1;
            });
            for (size_t k = 0; k < fluxes.size(); ++k) {
                const int src = fluxes[k].source;
                nextOut[k] = outHead[src];
                outHead[src] = static_cast<int>(k);
            }

            auto &height = parent;
            auto &cursor = root;
            constexpr double edgeEpsilon = 1e-12;
            double spareThreshold = 1e-4;
            const int unreachable = N * 2;
            auto globalRelabel = [&]() {
                for (int i : touched) {
                    height[i] = unreachable;
                    cursor[i] = incomingHead[i];
                }
                search.clear();
                for (int i : touched)
                    if (future[i] < capacity(i) - spareThreshold) {
                        height[i] = 0;
                        search.push_back(i);
                    }
                for (size_t k = 0; k < search.size(); ++k) {
                    const int i = search[k];
                    for (int f = outHead[i]; f >= 0; f = nextOut[f]) {
                        const auto &edge = fluxes[f];
                        if (edge.target < 0 || edge.amount <= edgeEpsilon || height[edge.target] != unreachable)
                            continue;
                        height[edge.target] = height[i] + 1;
                        search.push_back(edge.target);
                    }
                }
            };
            auto relabel = [&](int i) {
                int minimum = unreachable;
                for (int k = incomingHead[i]; k >= 0; k = nextFlux[k])
                    if (fluxes[k].amount > edgeEpsilon) minimum = std::min(minimum, height[fluxes[k].source]);
                height[i] = minimum < unreachable ? minimum + 1 : unreachable;
                cursor[i] = incomingHead[i];
            };

            const size_t qCap = touched.size() + 1;
            if (pending.size() < qCap) pending.resize(qCap);
            size_t qHead = 0, qTail = 0;
            auto pushQueue = [&](int i) noexcept {
                pending[qTail] = i;
                if (++qTail == qCap) qTail = 0;
            };
            auto popQueue = [&]() noexcept {
                const int i = pending[qHead];
                if (++qHead == qCap) qHead = 0;
                return i;
            };
            auto enqueue = [&](int i) noexcept {
                if (!marked[i] && future[i] > capacity(i) + 2e-6 && height[i] < unreachable) {
                    marked[i] = 1;
                    pushQueue(i);
                }
            };

            for (int pass = 0; pass < 2; ++pass) {
                if (std::none_of(touched.begin(), touched.end(), [&](int i) { return future[i] > capacity(i) + 2e-6; }))
                    break;
                spareThreshold = pass == 0 ? 1e-4 : edgeEpsilon;
                globalRelabel();
                for (int i : touched)
                    enqueue(i);
                size_t discharges = 0;
                while (qHead != qTail) {
                    const int i = popQueue();
                    marked[i] = 0;
                    while (future[i] > capacity(i) + 2e-6 && height[i] < unreachable) {
                        int k = cursor[i];
                        if (k < 0) {
                            relabel(i);
                            continue;
                        }
                        auto &edge = fluxes[k];
                        const int j = edge.source;
                        if (edge.amount <= edgeEpsilon) {
                            cursor[i] = nextFlux[k];
                            continue;
                        }
                        if (height[j] == 0 && future[j] >= capacity(j) - spareThreshold) relabel(j);
                        if (height[i] != height[j] + 1) {
                            cursor[i] = nextFlux[k];
                            continue;
                        }
                        double amount = std::min(future[i] - capacity(i), edge.amount);
                        if (height[j] == 0) amount = std::min(amount, capacity(j) - future[j]);
                        if (amount <= edgeEpsilon) {
                            cursor[i] = nextFlux[k];
                            continue;
                        }
                        edge.amount -= amount;
                        future[i] -= amount;
                        future[j] += amount;
                        enqueue(j);
                    }
                    if (++discharges >= std::max<size_t>(1, touched.size() * 4)) {
                        globalRelabel();
                        discharges = 0;
                        for (int j : touched)
                            enqueue(j);
                    }
                }
            }
        }

        runRows(static_cast<int>(touched.size()), [&](int t0, int t1) {
            for (int idx = t0; idx < t1; ++idx)
                outgoingFraction[touched[idx]] = 0.0;
        });
        transferFraction.resize(fluxes.size());
        runRows(static_cast<int>(fluxes.size()), [&](int k0, int k1) {
            for (int k = k0; k < k1; ++k) {
                const auto &f = fluxes[k];
                transferFraction[k] = static_cast<double>(f.amount) / fill[f.source];
            }
        });
        for (size_t k = 0; k < fluxes.size(); ++k)
            outgoingFraction[fluxes[k].source] += transferFraction[k];

        const int touchedCount = static_cast<int>(touched.size());
        if (activeCount == 1) {
            const size_t id = species[0];
            const bool hasAge = (m_hasAgeMask & (1u << id)) != 0;
            float *__restrict amt = m_amount[id].data();
            float *__restrict heat = m_heat[id].data();
            float *__restrict age = m_age[id].data();
            runRows(touchedCount, [&](int first, int last) {
                for (int cell = first; cell < last; ++cell) {
                    const int i = touched[cell];
                    const double remaining = std::max(0.0, 1.0 - outgoingFraction[i]);
                    double q = amt[i] * remaining, hVal = heat[i] * remaining;
                    double aVal = hasAge ? age[i] * remaining : 0.0;
                    for (int k = incomingHead[i]; k >= 0; k = nextFlux[k]) {
                        const int source = fluxes[k].source;
                        const double fraction = transferFraction[k];
                        q += amt[source] * fraction;
                        hVal += heat[source] * fraction;
                        if (hasAge) aVal += age[source] * fraction;
                    }
                    m_next[i] = static_cast<float>(q);
                    m_nextHeat[i] = static_cast<float>(hVal);
                    if (hasAge) m_nextAge[i] = static_cast<float>(aVal);
                }
            });
            runRows(touchedCount, [&](int first, int last) {
                for (int cell = first; cell < last; ++cell) {
                    const int i = touched[cell];
                    amt[i] = m_next[i];
                    heat[i] = m_nextHeat[i];
                    if (hasAge) age[i] = m_nextAge[i];
                }
            });
        } else {
            // Walk incomingHead once across all active liquid species into contiguous staging.
            const size_t stride = activeCount * 3;
            gathered.resize(static_cast<size_t>(touchedCount) * stride);
            runRows(touchedCount, [&](int first, int last) {
                for (int cell = first; cell < last; ++cell) {
                    const int i = touched[cell];
                    const double remaining = std::max(0.0, 1.0 - outgoingFraction[i]);
                    float *dst = gathered.data() + static_cast<size_t>(cell) * stride;
                    for (size_t s = 0; s < activeCount; ++s) {
                        const size_t id = species[s];
                        double q = m_amount[id][i] * remaining;
                        double hVal = m_heat[id][i] * remaining;
                        double aVal = m_age[id][i] * remaining;
                        for (int k = incomingHead[i]; k >= 0; k = nextFlux[k]) {
                            const int source = fluxes[k].source;
                            const double fraction = transferFraction[k];
                            q += m_amount[id][source] * fraction;
                            hVal += m_heat[id][source] * fraction;
                            aVal += m_age[id][source] * fraction;
                        }
                        dst[s * 3 + 0] = static_cast<float>(q);
                        dst[s * 3 + 1] = static_cast<float>(hVal);
                        dst[s * 3 + 2] = static_cast<float>(aVal);
                    }
                }
            });
            runRows(touchedCount, [&](int first, int last) {
                for (int cell = first; cell < last; ++cell) {
                    const int i = touched[cell];
                    const float *src = gathered.data() + static_cast<size_t>(cell) * stride;
                    for (size_t s = 0; s < activeCount; ++s) {
                        const size_t id = species[s];
                        m_amount[id][i] = src[s * 3 + 0];
                        m_heat[id][i] = src[s * 3 + 1];
                        m_age[id][i] = src[s * 3 + 2];
                    }
                }
            });
        }
    }
}

void ContinuumTransport::advect(std::span<const float> u, std::span<const float> v, std::span<const uint8_t> solid,
                                float dt, bool closed, std::optional<PhaseState> phase) {
    const int W = m_width, H = m_height;
    if (u.size() != static_cast<size_t>(H) * (W + 1) || v.size() != static_cast<size_t>(H + 1) * W ||
        solid.size() != m_next.size() || !std::isfinite(dt) || dt < 0.0f)
        throw std::invalid_argument("Invalid continuum transport fields");

    auto runRows = [&](int count, auto &&fn) {
        if (m_pool && count >= 16)
            m_pool->parallelFor(0, count, fn);
        else
            fn(0, count);
    };

    const int chunks = (m_pool && H >= kChunkCount) ? kChunkCount : 1;
    std::array<float, kChunkCount * kChunkPad> chunkMaxOut{};
    std::atomic<bool> nonFinite{false};

    auto buildWeights = [&](int c0, int c1) {
        for (int c = c0; c < c1; ++c) {
            const int y0 = (c * H) / chunks;
            const int y1 = ((c + 1) * H) / chunks;
            float localMax = 0.0f;
            for (int y = y0; y < y1; ++y) {
                const float *uRow = u.data() + static_cast<size_t>(y) * (W + 1);
                for (int x = 0; x <= W; ++x)
                    if (!std::isfinite(uRow[x])) {
                        nonFinite.store(true, std::memory_order_relaxed);
                        return;
                    }
                const float *vRow = v.data() + static_cast<size_t>(y) * W;
                const float *vNext = vRow + W;
                for (int x = 0; x < W; ++x) {
                    if (!std::isfinite(vRow[x])) {
                        nonFinite.store(true, std::memory_order_relaxed);
                        return;
                    }
                    const int i = y * W + x;
                    auto open = [&](int nx, int ny) noexcept {
                        return nx < 0 || ny < 0 || nx >= W || ny >= H ? !closed : solid[ny * W + nx] == 0;
                    };
                    auto &w = m_weights[i];
                    w = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
                    if (solid[i]) continue;
                    float outgoing = 0.0f;
                    auto face = [&](bool passable, bool inside, float speed, float &incoming) noexcept {
                        if (!passable) return;
                        outgoing += std::max(0.0f, speed);
                        if (inside) incoming = std::max(0.0f, -speed);
                    };
                    face(open(x - 1, y), x > 0, -uRow[x], w.left);
                    face(open(x + 1, y), x + 1 < W, uRow[x + 1], w.right);
                    face(open(x, y - 1), y > 0, -vRow[x], w.up);
                    face(open(x, y + 1), y + 1 < H, vNext[x], w.down);
                    w.keep = outgoing;
                    localMax = std::max(localMax, outgoing);
                }
            }
            if (c == chunks - 1) {
                const float *vLast = v.data() + static_cast<size_t>(H) * W;
                for (int x = 0; x < W; ++x)
                    if (!std::isfinite(vLast[x])) {
                        nonFinite.store(true, std::memory_order_relaxed);
                        return;
                    }
            }
            chunkMaxOut[c * kChunkPad] = localMax;
        }
    };
    if (chunks > 1)
        m_pool->parallelFor(0, chunks, buildWeights);
    else
        buildWeights(0, chunks);

    if (nonFinite.load(std::memory_order_relaxed)) throw std::invalid_argument("Non-finite face velocity");

    float maxOutflow = 0.0f;
    for (int c = 0; c < chunks; ++c)
        maxOutflow = std::max(maxOutflow, chunkMaxOut[c * kChunkPad]);
    if (dt == 0.0f || maxOutflow == 0.0f) return;

    // Tight multidimensional CFL bound, using actual outgoing face rates.
    const double required = std::ceil(static_cast<double>(dt) * maxOutflow / 0.9);
    if (required > 4096.0) throw std::invalid_argument("Continuum step requires too many substeps");
    const int steps = std::max(1, static_cast<int>(required));
    const float h = dt / static_cast<float>(steps);

    runRows(H, [&](int y0, int y1) {
        const size_t begin = static_cast<size_t>(y0) * W;
        const size_t end = static_cast<size_t>(y1) * W;
        for (size_t i = begin; i < end; ++i) {
            auto &w = m_weights[i];
            w.keep = 1.0f - w.keep * h;
            w.left *= h;
            w.right *= h;
            w.up *= h;
            w.down *= h;
        }
    });

    uint32_t candidateMask = m_activeMask & kFluidMask;
    if (phase) candidateMask &= (*phase == PhaseState::Liquid ? kLiquidMask : kGasMask);
    if (!candidateMask) return;

    std::array<size_t, kMaterialCount> activeSpecies{};
    size_t activeCount = 0;
    for (uint32_t m = candidateMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        if (std::any_of(m_amount[id].begin(), m_amount[id].end(), [](float q) { return q > 0.0f; }))
            activeSpecies[activeCount++] = id;
        else
            m_activeMask &= ~(1u << id);
    }

    for (int step = 0; step < steps; ++step) {
        for (size_t s = 0; s < activeCount; ++s) {
            const size_t species = activeSpecies[s];
            const bool hasAge = (m_hasAgeMask & (1u << species)) != 0;
            auto &channel = m_amount[species];
            const float *__restrict srcAmt = channel.data();
            const float *__restrict srcHeat = m_heat[species].data();
            const float *__restrict srcAge = m_age[species].data();
            const Weights *__restrict wPtr = m_weights.data();
            float *__restrict dstAmt = m_next.data();
            float *__restrict dstHeat = m_nextHeat.data();
            float *__restrict dstAge = m_nextAge.data();

            runRows(H, [&](int y0, int y1) {
                for (int y = y0; y < y1; ++y) {
                    const int row = y * W;
                    const int upOff = y > 0 ? -W : 0;
                    const int dnOff = y + 1 < H ? W : 0;
                    for (int x = 0; x < W; ++x) {
                        const int i = row + x;
                        const int l = x > 0 ? i - 1 : i, r = x + 1 < W ? i + 1 : i;
                        const int up = i + upOff, down = i + dnOff;
                        const auto &w = wPtr[i];
                        auto gather = [&](const float *__restrict field) noexcept {
                            return field[i] * w.keep + field[l] * w.left + field[r] * w.right + field[up] * w.up +
                                   field[down] * w.down;
                        };
                        dstAmt[i] = gather(srcAmt);
                        dstHeat[i] = gather(srcHeat);
                        if (hasAge) dstAge[i] = gather(srcAge);
                    }
                }
            });
            channel.swap(m_next);
            m_heat[species].swap(m_nextHeat);
            if (hasAge) m_age[species].swap(m_nextAge);
        }
    }
}

} // namespace sim
