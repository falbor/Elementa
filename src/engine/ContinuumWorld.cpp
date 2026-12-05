#include "sim/ContinuumInterface.hpp"
#include "sim/SimWorld.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace sim {

namespace {

constexpr float liquidViscosity(MaterialId material) noexcept {
    switch (material) {
    case MaterialId::Oil:
        return 0.12f;
    case MaterialId::Lava:
        return 0.18f;
    case MaterialId::MoltenGlass:
        return 0.22f;
    case MaterialId::MoltenMetal:
        return 0.03f;
    case MaterialId::Nitro:
        return 0.04f;
    case MaterialId::Acid:
        return 0.012f;
    case MaterialId::SaltWater:
        return 0.010f;
    default:
        return 0.008f;
    }
}

constexpr std::array<float, kMaterialCount> buildLiquidViscosityLut() noexcept {
    std::array<float, kMaterialCount> lut{};
    for (size_t id = 0; id < kMaterialCount; ++id) {
        const auto m = static_cast<MaterialId>(id);
        if (kMaterialTable[id].phase == PhaseState::Liquid) lut[id] = liquidViscosity(m);
    }
    return lut;
}

inline constexpr auto kLiquidViscosityLut = buildLiquidViscosityLut();

constexpr uint32_t buildLiquidMask() noexcept {
    uint32_t mask = 0;
    for (size_t id = 0; id < kMaterialCount; ++id)
        if (kMaterialTable[id].phase == PhaseState::Liquid) mask |= (1u << id);
    return mask;
}

inline constexpr uint32_t kLiquidMask = buildLiquidMask();

} // namespace

void SimWorld::enableContinuum() {
    if (m_continuum) return;
    m_continuum = std::make_unique<ContinuumTransport>(m_width, m_height, &m_pool);
    m_continuumPressure = std::make_unique<ContinuumPressure>(m_width, m_height, &m_pool);
    m_continuumMomentum = std::make_unique<ContinuumMomentum>(m_width, m_height, &m_pool);
    m_contViscosity.resize(m_count);
    m_contGravityX.resize(m_count);
    m_contGravityY.resize(m_count);
    m_contCapacity.resize(m_count);
    m_contConductivity.resize(m_count);
    m_contU.assign(static_cast<size_t>(m_width + 1) * m_height, 0.0f);
    m_contV.assign(static_cast<size_t>(m_height + 1) * m_width, 0.0f);
    m_contVolume.resize(m_count);
    m_contDensity.resize(m_count);
    m_contSurface.resize(m_count);
    for (int i = 0; i < m_count; ++i)
        resetContinuumCell(i, fromIdx(m_mat[i]));
    auto liquidVelocity = [&](int x, int y, bool vertical) {
        const int i = std::clamp(y, 0, m_height - 1) * m_width + std::clamp(x, 0, m_width - 1);
        if (getMaterial(fromIdx(m_mat[i])).phase != PhaseState::Liquid) return 0.0f;
        return vertical ? m_vy[i] : m_vx[i];
    };
    m_pool.parallelFor(0, m_height, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x <= m_width; ++x)
                m_contU[y * (m_width + 1) + x] = 0.5f * (liquidVelocity(x - 1, y, false) + liquidVelocity(x, y, false));
    });
    m_pool.parallelFor(0, m_height + 1, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x < m_width; ++x)
                m_contV[y * m_width + x] = 0.5f * (liquidVelocity(x, y - 1, true) + liquidVelocity(x, y, true));
    });
}

void SimWorld::resetContinuumCell(int i, MaterialId material) {
    m_continuum->clearCell(i % m_width, i / m_width);
    m_continuum->setState(material, i % m_width, i / m_width, 1.0f, m_tempK[i], std::max(0.0f, m_life[i]));
}

void SimWorld::refreshContinuumProxy(int i, const std::array<const float *, kMaterialCount> *amounts) {
    float maximum = 0.02f;
    MaterialId dominant = MaterialId::Air;
    const uint32_t mask = m_continuum->activeSpeciesMask() & ~1u;
    for (uint32_t m = mask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        const float amount = amounts ? (*amounts)[id][i] : m_continuum->field(static_cast<MaterialId>(id))[i];
        if (amount > maximum) {
            maximum = amount;
            dominant = static_cast<MaterialId>(id);
        }
    }
    m_mat[i] = toIdx(dominant);
    if (getMaterial(dominant).phase != PhaseState::StaticSolid)
        m_life[i] = m_continuum->lifetime(dominant, i % m_width, i / m_width);
}

void SimWorld::setFluidStateAt(MaterialId species, int x, int y, float amount, float temperature) {
    if (!ContinuumTransport::isSpecies(species) || !std::isfinite(amount) || amount < 0.0f ||
        !std::isfinite(temperature) || temperature < 1.0f || temperature > 8000.0f)
        throw std::invalid_argument("Invalid fractional fluid state");
    if (!inBounds(x, y)) return;
    enableContinuum();
    const float previous = m_continuum->amount(species, x, y);
    const float air = m_continuum->amount(MaterialId::Air, x, y);
    m_continuum->setState(MaterialId::Air, x, y, std::max(0.0f, air + previous - amount), m_tempK[index(x, y)], 0.0f);
    m_continuum->setState(species, x, y, amount, temperature,
                          species == MaterialId::Smoke || species == MaterialId::Steam ? 350.0f
                          : species == MaterialId::Acid                                ? 100.0f
                                                                                       : 0.0f);
    double energy = 0.0, capacity = 0.0;
    for (uint32_t m = m_continuum->activeSpeciesMask(); m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        const auto matId = static_cast<MaterialId>(id);
        const double c = m_continuum->amount(matId, x, y) * kMaterialTable[id].heatCapacity;
        if (c == 0.0) continue;
        capacity += c;
        energy += c * m_continuum->temperature(matId, x, y);
    }
    if (capacity > 0.0) m_tempK[index(x, y)] = static_cast<float>(energy / capacity);
    refreshContinuumProxy(index(x, y));
}

double SimWorld::fluidAmount(MaterialId species) const {
    return m_continuum ? m_continuum->total(species) : static_cast<double>(countMaterial(species));
}

float SimWorld::fluidAmountAt(MaterialId species, int x, int y) const {
    if (!inBounds(x, y)) return 0.0f;
    return m_continuum ? m_continuum->amount(species, x, y) : (fromIdx(m_mat[index(x, y)]) == species ? 1.0f : 0.0f);
}

std::array<float, 4> SimWorld::fluidVisualAt(int x, int y) const {
    if (!m_continuum || !inBounds(x, y)) return {};
    return m_continuum->visualAt(x, y);
}

void SimWorld::refreshContinuumThermalProperties() {
    const uint32_t mask = m_continuum->activeSpeciesMask();
    std::array<const float *, kMaterialCount> amounts{};
    std::array<float, kMaterialCount> heatCap{}, thermCond{};
    size_t activeCount = 0;
    for (uint32_t m = mask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        amounts[activeCount] = m_continuum->field(static_cast<MaterialId>(id)).data();
        heatCap[activeCount] = kMaterialTable[id].heatCapacity;
        thermCond[activeCount] = kMaterialTable[id].thermalConductivity;
        ++activeCount;
    }

    const int W = m_width, H = m_height;
    float *__restrict capOut = m_contCapacity.data();
    float *__restrict condOut = m_contConductivity.data();
    m_pool.parallelFor(0, H, [&](int y0, int y1) {
        const int begin = y0 * W;
        const int end = y1 * W;
        for (int i = begin; i < end; ++i) {
            float cap = 0.0f, cond = 0.0f, fill = 0.0f;
            for (size_t s = 0; s < activeCount; ++s) {
                const float q = amounts[s][i];
                if (q == 0.0f) continue;
                cap += q * heatCap[s];
                cond += q * thermCond[s];
                fill += q;
            }
            capOut[i] = std::max(1e-6f, cap);
            condOut[i] = fill > 0.0f ? cond / fill : 0.0f;
        }
    });
}

void SimWorld::stepContinuum() {
    using Clock = std::chrono::steady_clock;
    const auto beginTime = Clock::now();
    const int W = m_width, H = m_height;
    const bool closed = m_boundaryMode == BoundaryMode::Closed;
    m_continuum->synchronizeTemperature(m_tempK);
    m_continuum->age(MaterialId::Smoke, 1.0f, true);
    m_continuum->age(MaterialId::Steam, 0.4f, false);

    const uint32_t liquidMask = m_continuum->activeSpeciesMask() & kLiquidMask;
    std::array<const float *, kMaterialCount> liqAmounts{};
    std::array<float, kMaterialCount> liqDens{}, liqVisc{};
    size_t liqCount = 0;
    for (uint32_t m = liquidMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        liqAmounts[liqCount] = m_continuum->field(static_cast<MaterialId>(id)).data();
        liqDens[liqCount] = kMaterialTable[id].density;
        liqVisc[liqCount] = kLiquidViscosityLut[id];
        ++liqCount;
    }

    constexpr int kChunks = 32;
    const int chunks = H >= kChunks ? kChunks : 1;
    std::array<float, kChunks> chunkMinDens{}, chunkMaxDens{};
    m_pool.parallelFor(0, chunks, [&](int c0, int c1) {
        for (int c = c0; c < c1; ++c) {
            const int y0 = (c * H) / chunks;
            const int y1 = ((c + 1) * H) / chunks;
            float localMin = std::numeric_limits<float>::max();
            float localMax = 0.0f;
            for (int y = y0; y < y1; ++y) {
                const int row = y * W;
                const bool borderY = closed && (y == 0 || y == H - 1);
                for (int x = 0; x < W; ++x) {
                    const int i = row + x;
                    float vol = 0.0f, dens = 0.0f, visc = 0.0f;
                    for (size_t s = 0; s < liqCount; ++s) {
                        const float q = liqAmounts[s][i];
                        if (q == 0.0f) continue;
                        vol += q;
                        dens += q * liqDens[s];
                        visc += q * liqVisc[s];
                    }
                    computeGravityAt(x, y, m_contGravityX[i], m_contGravityY[i]);
                    m_contVolume[i] = vol;
                    const float invVol = vol > 1e-6f ? (1.0f / vol) : 0.0f;
                    const float cellDens = vol > 1e-6f ? dens * invVol : 1.0f;
                    m_contDensity[i] = cellDens;
                    m_contViscosity[i] = vol > 1e-6f ? visc * invVol : 0.0f;
                    const auto &matProps = getMaterial(fromIdx(m_mat[i]));
                    const uint8_t isSolid = (matProps.isSolidObstacle() || matProps.phase == PhaseState::Powder ||
                                             borderY || (closed && (x == 0 || x == W - 1)))
                                                ? 1u
                                                : 0u;
                    m_solidMask[i] = isSolid;
                    if (!isSolid && vol > 1e-6f) {
                        localMin = std::min(localMin, cellDens);
                        localMax = std::max(localMax, cellDens);
                    }
                }
            }
            chunkMinDens[c] = localMin;
            chunkMaxDens[c] = localMax;
        }
    });

    float minimumDensity = std::numeric_limits<float>::max(), maximumDensity = 0.0f;
    for (int c = 0; c < chunks; ++c) {
        minimumDensity = std::min(minimumDensity, chunkMinDens[c]);
        maximumDensity = std::max(maximumDensity, chunkMaxDens[c]);
    }

    m_continuumMomentum->advance(m_contU, m_contV, m_contViscosity, m_solidMask, 1.0f, closed);
    // Advected face momentum under gravity; pressure projects the liquid
    // domain against its free surface, rather than moving whole material cells.
    m_pool.parallelFor(0, H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * W;
            const int fxRow = y * (W + 1);
            for (int x = 0; x <= W; ++x) {
                const int l = row + std::max(0, x - 1), r = row + std::min(W - 1, x);
                const bool wet = m_contVolume[l] > 1e-6f || m_contVolume[r] > 1e-6f;
                float &speed = m_contU[fxRow + x];
                if (wet) {
                    const float gx = 0.5f * (m_contGravityX[l] + m_contGravityX[r]);
                    speed = std::clamp((speed + gx) * 0.995f + 0.01f * (m_airVx[l] + m_airVx[r]), -4.0f, 4.0f);
                } else {
                    speed = 0.0f;
                }
            }
        }
    });
    m_pool.parallelFor(0, H + 1, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int aRow = std::max(0, y - 1) * W;
            const int bRow = std::min(H - 1, y) * W;
            const int fyRow = y * W;
            for (int x = 0; x < W; ++x) {
                const int a = aRow + x, b = bRow + x;
                const bool wet = m_contVolume[a] > 1e-6f || m_contVolume[b] > 1e-6f;
                float &speed = m_contV[fyRow + x];
                if (wet) {
                    const float gy = 0.5f * (m_contGravityY[a] + m_contGravityY[b]);
                    speed = std::clamp((speed + gy) * 0.995f + 0.01f * (m_airVy[a] + m_airVy[b]), -4.0f, 4.0f);
                } else {
                    speed = 0.0f;
                }
            }
        }
    });

    const auto pressureTime = Clock::now();
    reconstructSurface(W, H, m_contVolume, m_solidMask, m_contSurface, &m_pool);
    // Atmospheric pressure starts at the actual free surface. Extending the
    // pressure domain into a band of air supports dilute liquid in mid-air.
    const auto projection =
        m_continuumPressure->project(m_contU, m_contV, m_contVolume, m_contDensity, m_solidMask, 1.0f, closed, 2000,
                                     maximumDensity > 4.0f * minimumDensity ? 1e-5f : 1e-6f, m_contSurface);
    m_stats.continuumDivergence = projection.divergenceAfter;
    m_stats.continuumPressureIterations = projection.iterations;
    m_stats.continuumPressureConverged = projection.converged;

    // Limit the entire projected field by one factor: unlike per-face clipping,
    // this preserves its divergence constraint during strong shock impulses.
    std::array<float, kChunks> chunkMaxU{}, chunkMaxV{};
    m_pool.parallelFor(0, chunks, [&](int c0, int c1) {
        for (int c = c0; c < c1; ++c) {
            const int y0 = (c * H) / chunks;
            const int y1 = ((c + 1) * H) / chunks;
            float maxU = 0.0f, maxV = 0.0f;
            for (size_t i = static_cast<size_t>(y0) * (W + 1); i < static_cast<size_t>(y1) * (W + 1); ++i)
                maxU = std::max(maxU, std::abs(m_contU[i]));
            const int vy1 = (c == chunks - 1) ? (H + 1) : y1;
            for (size_t i = static_cast<size_t>(y0) * W; i < static_cast<size_t>(vy1) * W; ++i)
                maxV = std::max(maxV, std::abs(m_contV[i]));
            chunkMaxU[c] = maxU;
            chunkMaxV[c] = maxV;
        }
    });
    float maximumSpeed = 0.0f;
    for (int c = 0; c < chunks; ++c)
        maximumSpeed = std::max({maximumSpeed, chunkMaxU[c], chunkMaxV[c]});
    if (maximumSpeed > 4.0f) {
        const float scale = 4.0f / maximumSpeed;
        m_pool.parallelFor(0, H, [&](int y0, int y1) {
            for (size_t i = static_cast<size_t>(y0) * (W + 1); i < static_cast<size_t>(y1) * (W + 1); ++i)
                m_contU[i] *= scale;
        });
        m_pool.parallelFor(0, H + 1, [&](int y0, int y1) {
            for (size_t i = static_cast<size_t>(y0) * W; i < static_cast<size_t>(y1) * W; ++i)
                m_contV[i] *= scale;
        });
    }

    const auto transportTime = Clock::now();
    m_continuum->advectLiquids(m_contU, m_contV, m_solidMask, 1.0f, closed);
    m_continuum->separateLiquids(m_contGravityX, m_contGravityY, m_solidMask, 1.0f);

    auto &gasU = m_continuum->gasScratchU();
    auto &gasV = m_continuum->gasScratchV();
    m_pool.parallelFor(0, H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * W;
            const int fxRow = y * (W + 1);
            for (int x = 0; x <= W; ++x)
                gasU[fxRow + x] = 0.5f * (m_airVx[row + std::max(0, x - 1)] + m_airVx[row + std::min(W - 1, x)]);
        }
    });
    m_pool.parallelFor(0, H + 1, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int aRow = std::max(0, y - 1) * W;
            const int bRow = std::min(H - 1, y) * W;
            const int fyRow = y * W;
            for (int x = 0; x < W; ++x)
                gasV[fyRow + x] = 0.5f * (m_airVy[aRow + x] + m_airVy[bRow + x]);
        }
    });
    m_continuum->advect(gasU, gasV, m_solidMask, 1.0f, closed, PhaseState::EmptyGas);
    m_continuum->diffuseGases(m_solidMask, 1.0f);

    const auto viewTime = Clock::now();
    // A dominant-material view supports the existing inspector and reaction
    // bridge. Species fields, including sub-threshold tails, own the mass.
    const uint32_t activeMask = m_continuum->activeSpeciesMask();
    std::array<size_t, kMaterialCount> activeIds{};
    std::array<const float *, kMaterialCount> amounts{}, heat{}, age{};
    std::array<float, kMaterialCount> heatCap{};
    size_t activeCount = 0;
    for (uint32_t m = activeMask; m; m &= m - 1) {
        const size_t id = static_cast<size_t>(std::countr_zero(m));
        const auto matId = static_cast<MaterialId>(id);
        activeIds[activeCount] = id;
        amounts[activeCount] = m_continuum->field(matId).data();
        heat[activeCount] = m_continuum->heatField(matId).data();
        age[activeCount] = m_continuum->ageField(matId).data();
        heatCap[activeCount] = kMaterialTable[id].heatCapacity;
        ++activeCount;
    }

    std::array<int, kMaterialCount> activeSlot{};
    activeSlot.fill(-1);
    for (size_t s = 0; s < activeCount; ++s)
        activeSlot[activeIds[s]] = static_cast<int>(s);

    m_pool.parallelFor(0, H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * W;
            const int fxRow = y * (W + 1);
            for (int x = 0; x < W; ++x) {
                const int i = row + x;
                const auto old = fromIdx(m_mat[i]);
                if (old != MaterialId::Air && !ContinuumTransport::isSpecies(old)) continue;
                float dominantAmount = 0.02f;
                auto dominant = MaterialId::Air;
                double energy = 0.0, capacity = 0.0;
                for (size_t s = 0; s < activeCount; ++s) {
                    const float value = amounts[s][i];
                    if (value == 0.0f) continue;
                    const double hc = heatCap[s];
                    capacity += value * hc;
                    energy += static_cast<double>(heat[s][i]) * hc;
                    const auto matId = static_cast<MaterialId>(activeIds[s]);
                    if (matId != MaterialId::Air && value > dominantAmount) {
                        dominantAmount = value;
                        dominant = matId;
                    }
                }
                m_mat[i] = toIdx(dominant);
                if (capacity > 1e-8) m_tempK[i] = std::clamp(static_cast<float>(energy / capacity), 1.0f, 8000.0f);
                if (dominant != MaterialId::Air) {
                    if (getMaterial(dominant).phase == PhaseState::EmptyGas) {
                        m_vx[i] = m_airVx[i];
                        m_vy[i] = m_airVy[i];
                    } else {
                        m_vx[i] = 0.5f * (m_contU[fxRow + x] + m_contU[fxRow + x + 1]);
                        m_vy[i] = 0.5f * (m_contV[i] + m_contV[i + W]);
                    }
                    const int slot = activeSlot[static_cast<size_t>(dominant)];
                    m_life[i] = age[slot][i] / amounts[slot][i];
                }
            }
        }
    });
    m_continuum->refreshVisual();

    const auto endTime = Clock::now();
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    m_stats.continuumMomentumMs = ms(beginTime, pressureTime);
    m_stats.continuumPressureMs = ms(pressureTime, transportTime);
    m_stats.continuumTransportMs = ms(transportTime, viewTime);
    m_stats.continuumViewMs = ms(viewTime, endTime);
}

} // namespace sim
