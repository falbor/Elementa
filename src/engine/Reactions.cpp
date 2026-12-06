#include "sim/SimWorld.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace sim {

void SimWorld::stepReactions() {
    const int W = m_width;
    const int H = m_height;
    const bool leftToRight = (m_stats.tick & 1u) == 0u;
    const bool useCont = static_cast<bool>(m_continuum);
    const uint8_t airIdx = toIdx(MaterialId::Air);

    // m_solidMask is unused after stepFluidField(); reuse it as a per-tick reaction guard
    // so neighbor mutations never double-update in the same pass.
    std::fill(m_solidMask.begin(), m_solidMask.end(), 0);

    constexpr int dx4[4] = {-1, 1, 0, 0};
    constexpr int dy4[4] = {0, 0, -1, 1};
    // Conversions edit elements without reallocating species channels. Cache
    // channel addresses once, including initially empty reaction products.
    std::array<const float *, kMaterialCount> amounts{};
    if (useCont) {
        for (size_t id = 0; id < kMaterialCount; ++id) {
            amounts[id] = m_continuum->field(static_cast<MaterialId>(id)).data();
        }
        m_pool.parallelFor(0, H, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const int row = y * W;
                uint32_t mask = 0u;
                for (size_t id = 1; id < kMaterialCount; ++id) {
                    const float *__restrict field = amounts[id];
                    for (int x = 0; x < W; ++x) {
                        if (field[row + x] > 1e-6f) {
                            mask |= (1u << id);
                            break;
                        }
                    }
                }
                m_rowSpeciesMask[y] = mask;
            }
        });
    }

    for (int y = 0; y < H; ++y) {
        const uint32_t rowMask = useCont ? m_rowSpeciesMask[y] : 0u;
        if (useCont && rowMask == 0u) continue;

        const int xStart = leftToRight ? 0 : (W - 1);
        const int xEnd = leftToRight ? W : -1;
        const int xStep = leftToRight ? 1 : -1;

        for (int x = xStart; x != xEnd; x += xStep) {
            const int i = y * W + x;
            if (m_solidMask[i]) continue;
            if (!useCont && m_mat[i] == airIdx) continue;

            std::array<MaterialId, kMaterialCount> reactants{};
            size_t reactantCount = 0;
            if (useCont) {
                uint32_t rem = rowMask;
                while (rem != 0u) {
                    const unsigned id = static_cast<unsigned>(std::countr_zero(rem));
                    rem &= (rem - 1u);
                    if (amounts[id][i] > 1e-6f) {
                        reactants[reactantCount++] = static_cast<MaterialId>(id);
                    }
                }
                if (reactantCount == 0) continue;
            } else {
                reactants[reactantCount++] = fromIdx(m_mat[i]);
            }
            bool cellMutated = false;
            for (size_t reaction = 0; reaction < reactantCount; ++reaction) {
                const MaterialId mat = reactants[reaction];
                const float preAmount = useCont ? amounts[static_cast<size_t>(mat)][i] : 1.0f;
                if (mat == MaterialId::Air || (useCont && preAmount <= 1e-6f)) continue;
                // Reuse the established chemistry for each component present at
                // entry. Generated products wait until the next tick. Material ID
                // is only a temporary reaction view; fractions remain authoritative.
                struct ReactionView {
                    uint8_t &slot;
                    uint8_t original;
                    uint8_t target;
                    float &life;
                    float startLife;
                    ContinuumTransport *fields;
                    int x, y;
                    bool &mutated;
                    ~ReactionView() {
                        if (fields) {
                            const auto current = fromIdx(slot);
                            if (slot != target) {
                                mutated = true;
                            }
                            if ((slot != target || life != startLife) &&
                                getMaterial(current).phase != PhaseState::EmptyGas) {
                                fields->setLifetime(current, x, y, std::max(0.0f, life));
                            }
                            slot = original;
                        }
                    }
                } reactionView{m_mat[i],          m_mat[i], toIdx(mat), m_life[i],  m_life[i],
                               m_continuum.get(), x,        y,          cellMutated};
                m_mat[i] = toIdx(mat);
                if (useCont && getMaterial(mat).phase != PhaseState::StaticSolid) {
                    const float contLife = m_continuum->lifetime(mat, x, y);
                    m_life[i] = contLife;
                    reactionView.startLife = contLife;
                }

                const uint32_t rnd = hashCoord(x, y, m_stats.tick);
                const float reactedAmount = preAmount;

                // --- 0. Volcanic Geothermal Vent Feeder (tagged Bedrock with m_life >= 500) ---
                if (mat == MaterialId::Bedrock) {
                    if (m_life[i] < 500.0f || y <= 2) continue;

                    const uint64_t cycle = m_stats.tick % 96ull;
                    const bool erupting = (cycle >= 6ull && cycle < 26ull);
                    const bool simmering = (cycle >= 74ull);

                    // Keep magma chamber base superheated and unclogged without bypassing solid barriers
                    for (int dy = 1; dy <= 3; ++dy) {
                        const int ny = y - dy;
                        if (!inBounds(x, ny)) break;
                        const int ni = ny * W + x;
                        const MaterialId nm = fromIdx(m_mat[ni]);
                        if (nm == MaterialId::Bedrock) break;
                        if (nm == MaterialId::Air || nm == MaterialId::Smoke || nm == MaterialId::Steam ||
                            nm == MaterialId::Fire ||
                            (erupting && (nm == MaterialId::Stone || nm == MaterialId::Obsidian))) {
                            if (dy == 1 || erupting) {
                                convertCell(ni, MaterialId::Lava, false);
                                m_tempK[ni] = erupting ? 2050.0f : 1680.0f;
                                m_vy[ni] = erupting ? -3.4f : -0.4f;
                                m_solidMask[ni] = 1;
                            }
                        } else if (nm == MaterialId::Lava) {
                            m_tempK[ni] = std::max(m_tempK[ni], erupting ? 2050.0f : 1650.0f);
                        } else if (getMaterial(nm).isSolidObstacle()) {
                            break;
                        }
                    }

                    const int baseUp = (y - 1) * W + x;
                    const MaterialId baseMat = fromIdx(m_mat[baseUp]);
                    if (erupting) {
                        if (!getMaterial(baseMat).isSolidObstacle()) {
                            m_blastDiv[baseUp] += 1.05f;
                        }
                        const int minY = std::max(1, H * 16 / 100);
                        for (int ny = y - 1; ny >= minY; --ny) {
                            const int ni = ny * W + x;
                            const MaterialId nm = fromIdx(m_mat[ni]);
                            const int dy = y - ny;
                            if (nm == MaterialId::Bedrock ||
                                (dy > 4 && (nm == MaterialId::Stone || nm == MaterialId::Obsidian)) ||
                                (getMaterial(nm).isSolidObstacle() && nm != MaterialId::Stone &&
                                 nm != MaterialId::Obsidian)) {
                                break;
                            }
                            if (nm == MaterialId::Lava) {
                                const bool upperVent = (ny < H * 56 / 100);
                                const float pushY = upperVent ? 0.85f : 0.55f;
                                const float spreadX = upperVent ? 0.34f : 0.14f;
                                m_vy[ni] = std::clamp(m_vy[ni] - pushY, -8.5f, 8.5f);
                                m_vx[ni] = std::clamp(
                                    m_vx[ni] + static_cast<float>(
                                                   static_cast<int>((rnd + static_cast<uint32_t>(dy)) % 3u) - 1) *
                                                   spreadX,
                                    -4.5f, 4.5f);
                                m_airVy[ni] = std::clamp(m_airVy[ni] - 0.65f, -12.0f, 12.0f);
                                m_blastDiv[ni] += upperVent ? 0.32f : 0.18f;
                                m_tempK[ni] = std::max(m_tempK[ni], 1820.0f);

                                // Emit glowing sparks/fire at top of rising magma column
                                if (ny > 1 && fromIdx(m_mat[ni - W]) == MaterialId::Air && !m_solidMask[ni - W] &&
                                    ((rnd + static_cast<uint32_t>(dy)) % 7u) == 0u) {
                                    const int spIdx = ni - W;
                                    convertCell(spIdx, ((rnd & 1u) ? MaterialId::Spark : MaterialId::Fire), false);
                                    m_vx[spIdx] = static_cast<float>(static_cast<int>((rnd >> 3) % 5u) - 2) * 0.65f;
                                    m_vy[spIdx] = -4.6f;
                                    m_tempK[spIdx] = 2100.0f;
                                    m_solidMask[spIdx] = 1;
                                }
                            } else if (nm == MaterialId::Air || nm == MaterialId::Fire || nm == MaterialId::Smoke ||
                                       nm == MaterialId::Steam) {
                                m_airVy[ni] = std::clamp(m_airVy[ni] - 0.55f, -12.0f, 12.0f);
                            }
                        }
                    } else if (simmering && ((rnd % 6u) == 0u) && !getMaterial(baseMat).isSolidObstacle()) {
                        m_blastDiv[baseUp] += 0.14f;
                    }
                    continue;
                }

                const auto &props = getMaterial(mat);
                const float T = m_tempK[i];

                // --- 1. Energy & Gas Lifecycle ---
                if (mat == MaterialId::Fire) {
                    m_life[i] -= 1.0f;
                    const float flameMinT = (useCont && reactedAmount < 0.999f)
                                                ? (kAmbientTempK + (1080.0f - kAmbientTempK) * reactedAmount)
                                                : 1080.0f;
                    m_tempK[i] = std::max(T, flameMinT);
                    m_airVy[i] = std::clamp(m_airVy[i] - 0.07f * reactedAmount, -12.0f, 12.0f);

                    bool extinguished = false;
                    for (int k = 0; k < 4; ++k) {
                        const int nx = x + dx4[(k + rnd) & 3];
                        const int ny = y + dy4[(k + rnd) & 3];
                        if (!inBounds(nx, ny)) continue;
                        const int ni = ny * W + nx;
                        const MaterialId nm = fromIdx(m_mat[ni]);
                        if (nm == MaterialId::Water || nm == MaterialId::SaltWater) {
                            m_tempK[ni] += 55.0f * reactedAmount;
                            convertCell(i, (rnd & 1u) ? MaterialId::Steam : MaterialId::Smoke, true);
                            extinguished = true;
                            break;
                        }
                        if (nm == MaterialId::Ice || nm == MaterialId::Snow) {
                            m_tempK[ni] += 50.0f * reactedAmount;
                            convertCell(i, MaterialId::Steam, true);
                            extinguished = true;
                            break;
                        }
                        // Heat nearby air/gases to drive convective thermal plumes
                        if (nm == MaterialId::Air || nm == MaterialId::Smoke || nm == MaterialId::Steam) {
                            const float heatBoost = ((ny < y) ? 42.0f : 24.0f) * reactedAmount;
                            m_tempK[ni] = std::min(1550.0f, m_tempK[ni] + heatBoost);
                            m_airVy[ni] = std::clamp(m_airVy[ni] - 0.045f * reactedAmount, -12.0f, 12.0f);
                        }
                    }
                    if (extinguished) continue;

                    // Occasional rising embers (Sparks) and trailing Smoke wisps
                    if (y > 0 && (!useCont || reactedAmount >= 0.25f)) {
                        const int upIdx = (y - 1) * W + x;
                        if (fromIdx(m_mat[upIdx]) == MaterialId::Air && !m_solidMask[upIdx]) {
                            if (m_life[i] > 8.0f && (rnd % 110u) == 0u) {
                                convertCell(upIdx, MaterialId::Spark, false);
                                m_vx[upIdx] = static_cast<float>(static_cast<int>((rnd >> 4) % 3u) - 1) * 0.6f;
                                m_vy[upIdx] = -1.35f - static_cast<float>(rnd % 3u) * 0.25f;
                                m_life[upIdx] = 9.0f + static_cast<float>(rnd % 7u);
                                m_solidMask[upIdx] = 1;
                            } else if (m_life[i] < 14.0f && (rnd % 32u) == 0u) {
                                convertCell(upIdx, MaterialId::Smoke, true);
                                m_tempK[upIdx] = std::max(m_tempK[upIdx], 480.0f);
                                m_vy[upIdx] = -0.65f;
                                m_solidMask[upIdx] = 1;
                            }
                        }
                    }

                    if (m_life[i] <= 0.0f) {
                        const bool toSmoke = (rnd % 2u) == 0u;
                        convertCell(i, toSmoke ? MaterialId::Smoke : MaterialId::Air, true);
                        if (toSmoke) m_tempK[i] = std::max(m_tempK[i], 460.0f);
                    }
                    continue;
                }

                if (mat == MaterialId::Spark) {
                    m_life[i] -= 1.0f;
                    m_charge[i] = std::max(m_charge[i], 0.9f);
                    bool quenched = false;
                    for (int k = 0; k < 4; ++k) {
                        const int nx = x + dx4[(k + rnd) & 3];
                        const int ny = y + dy4[(k + rnd) & 3];
                        if (!inBounds(nx, ny)) continue;
                        const int ni = ny * W + nx;
                        const MaterialId nm = fromIdx(m_mat[ni]);
                        if (nm == MaterialId::Water || nm == MaterialId::SaltWater) {
                            m_tempK[ni] += 40.0f * reactedAmount;
                            convertCell(i, MaterialId::Steam, true);
                            quenched = true;
                            break;
                        }
                        if (nm == MaterialId::Air) {
                            m_tempK[ni] = std::min(1400.0f, m_tempK[ni] + 18.0f * reactedAmount);
                        }
                    }
                    if (quenched) continue;
                    if (m_life[i] <= 0.0f) {
                        convertCell(i, MaterialId::Air, true);
                    }
                    continue;
                }

                if (mat == MaterialId::Plasma) {
                    m_life[i] -= 1.0f;
                    m_tempK[i] = std::max(T, 3400.0f);
                    m_charge[i] = 1.4f;
                    m_blastDiv[i] += 0.08f * reactedAmount;
                    if (m_life[i] <= 0.0f) {
                        convertCell(i, ((rnd & 1u) ? MaterialId::Fire : MaterialId::Spark), true);
                    }
                    continue;
                }

                if (mat == MaterialId::Smoke) {
                    if (useCont) continue; // Lifetime travels with the concentration field.
                    m_life[i] -= 1.0f;
                    if (m_life[i] <= 0.0f) {
                        convertCell(i, MaterialId::Air, true);
                    }
                    continue;
                }

                if (mat == MaterialId::Steam) {
                    if (!useCont) m_life[i] -= 0.4f; // Continuum ages Steam inside stepContinuum().
                    if (T < props.condenseTempK && (rnd % 20u) == 0u) {
                        convertCell(i, MaterialId::Water, true);
                        m_tempK[i] = std::min(365.0f, T + 18.0f * reactedAmount); // Latent heat of condensation
                    } else if (m_life[i] <= 0.0f && T < 345.0f) {
                        convertCell(i, MaterialId::Water, true);
                    }
                    continue;
                }

                // --- 2. Phase Transitions (Melting / Boiling / Supercooled Freezing) ---
                if (mat == MaterialId::Ice || mat == MaterialId::Snow) {
                    if (T > props.meltTempK) {
                        convertCell(i, MaterialId::Water, true);
                        m_tempK[i] = std::max(std::min(T, 273.16f), T - 12.0f * reactedAmount); // Latent heat absorbed
                        continue;
                    }
                } else if (mat == MaterialId::Water) {
                    if (T >= props.boilTempK) {
                        convertCell(i, MaterialId::Steam, true);
                        m_tempK[i] = std::max(373.15f, T - 18.0f * reactedAmount);
                        m_vy[i] = -0.9f;
                        m_blastDiv[i] += 0.25f * reactedAmount;
                        continue;
                    }
                    if (T < props.freezeTempK) {
                        bool hasIceNucleus = false;
                        for (int k = 0; k < 4; ++k) {
                            const int nx = x + dx4[k];
                            const int ny = y + dy4[k];
                            if (!inBounds(nx, ny)) continue;
                            const int ni = ny * W + nx;
                            if (m_solidMask[ni]) continue; // Only nucleate from pre-existing crystals
                            const MaterialId nm = fromIdx(m_mat[ni]);
                            if (nm == MaterialId::Ice || nm == MaterialId::Snow) {
                                hasIceNucleus = true;
                                break;
                            }
                        }
                        if (hasIceNucleus && T < props.freezeTempK - 0.3f && (rnd % 3u) == 0u) {
                            convertCell(i, MaterialId::Ice, true);
                            m_tempK[i] = std::min(273.15f, T + 10.0f * reactedAmount);
                            m_solidMask[i] = 1;
                            continue;
                        }
                        if (T < props.freezeTempK - 6.0f) {
                            const uint32_t mod = (T < 258.0f) ? 4u : 10u;
                            if ((rnd % mod) == 0u) {
                                convertCell(i, MaterialId::Ice, true);
                                m_tempK[i] = std::min(273.15f, T + 12.0f * reactedAmount);
                                m_solidMask[i] = 1;
                                continue;
                            }
                        }
                    }
                } else if (mat == MaterialId::SaltWater) {
                    if (T >= props.boilTempK) {
                        if ((rnd % 4u) == 0u) {
                            convertCell(i, MaterialId::Salt, true);
                        } else {
                            convertCell(i, MaterialId::Steam, true);
                            m_vy[i] = -0.95f;
                            m_blastDiv[i] += 0.22f * reactedAmount;
                        }
                        continue;
                    }
                    if (T < props.freezeTempK - 2.0f && (rnd % 8u) == 0u) {
                        // Brine rejection: occasionally precipitate Salt crystals as SaltWater freezes
                        convertCell(i, ((rnd % 5u) == 0u) ? MaterialId::Salt : MaterialId::Ice, true);
                        m_solidMask[i] = 1;
                        continue;
                    }
                } else if (mat == MaterialId::Sand || mat == MaterialId::Glass) {
                    if (T >= props.meltTempK) {
                        convertCell(i, MaterialId::MoltenGlass, true);
                        continue;
                    }
                } else if (mat == MaterialId::MoltenGlass) {
                    if (T < props.freezeTempK) {
                        convertCell(i, MaterialId::Glass, true);
                        continue;
                    }
                } else if (mat == MaterialId::Stone) {
                    if (T >= props.meltTempK) {
                        convertCell(i, MaterialId::Lava, true);
                        continue;
                    }
                } else if (mat == MaterialId::Metal) {
                    if (T >= props.meltTempK) {
                        convertCell(i, MaterialId::MoltenMetal, true);
                        continue;
                    }
                } else if (mat == MaterialId::MoltenMetal) {
                    if (T < props.freezeTempK) {
                        convertCell(i, MaterialId::Metal, true);
                        continue;
                    }
                } else if (mat == MaterialId::Lava) {
                    if (useCont && T < props.freezeTempK) {
                        convertCell(i, MaterialId::Obsidian, true);
                        continue;
                    }
                    // Contact with Water/Ice rapidly quenches Lava -> Obsidian + Steam plume!
                    bool quenched = false;
                    if (useCont) {
                        for (MaterialId qMat :
                             {MaterialId::Water, MaterialId::SaltWater, MaterialId::Ice, MaterialId::Snow}) {
                            const float water = amounts[static_cast<size_t>(qMat)][i];
                            if (water <= 1e-6f) continue;
                            const float reacted = std::min(water, reactedAmount * 0.5f);
                            const bool saltPrecip = (qMat == MaterialId::SaltWater) && ((rnd % 7u) == 0u);
                            m_continuum->convertAmount(qMat, saltPrecip ? MaterialId::Salt : MaterialId::Steam, x, y,
                                                       reacted);
                            m_tempK[i] = std::max(273.15f, m_tempK[i] - 180.0f * (reacted / reactedAmount));
                            m_blastDiv[i] += 0.38f * reacted;
                            quenched = true;
                            cellMutated = true;
                        }
                    }
                    for (int k = 0; k < 4; ++k) {
                        const int nx = x + dx4[(k + rnd) & 3];
                        const int ny = y + dy4[(k + rnd) & 3];
                        if (!inBounds(nx, ny)) continue;
                        const int ni = ny * W + nx;
                        if (m_solidMask[ni]) continue;
                        const MaterialId nm = fromIdx(m_mat[ni]);
                        if (nm == MaterialId::Water || nm == MaterialId::SaltWater || nm == MaterialId::Ice ||
                            nm == MaterialId::Snow) {
                            const bool saltPrecip = (nm == MaterialId::SaltWater) && ((rnd % 7u) == 0u);
                            if (useCont) {
                                const float water = m_continuum->amount(nm, nx, ny);
                                const float reacted = std::min(water, reactedAmount * 0.25f);
                                if (reacted <= 0.0f) continue;
                                m_continuum->convertAmount(nm, saltPrecip ? MaterialId::Salt : MaterialId::Steam, nx,
                                                           ny, reacted);
                                refreshContinuumProxy(ni, &amounts);
                                m_tempK[ni] += 55.0f * reacted;
                                m_tempK[i] = std::max(273.15f, m_tempK[i] - 210.0f * (reacted / reactedAmount));
                                m_blastDiv[ni] += 0.38f * reacted;
                                m_solidMask[ni] = 1;
                                quenched = true;
                                continue;
                            }
                            convertCell(ni, saltPrecip ? MaterialId::Salt : MaterialId::Steam, false);
                            if (!saltPrecip) {
                                m_tempK[ni] = 435.0f;
                                m_vy[ni] = -1.35f;
                                m_vx[ni] = static_cast<float>(static_cast<int>((rnd >> 3) % 3u) - 1) * 0.45f;
                                m_blastDiv[ni] += 0.38f;
                            }
                            m_solidMask[ni] = 1;
                            m_tempK[i] = std::max(273.15f, m_tempK[i] - 210.0f);
                            quenched = true;
                        }
                    }
                    if (quenched && m_tempK[i] < 1300.0f) {
                        convertCell(i, MaterialId::Obsidian, true);
                        m_solidMask[i] = 1;
                        continue;
                    }
                    if (m_tempK[i] < props.freezeTempK) {
                        convertCell(i, (rnd & 3u) == 0u ? MaterialId::Obsidian : MaterialId::Stone, true);
                        continue;
                    }
                } else if (mat == MaterialId::Acid) {
                    if (T >= props.boilTempK) {
                        convertCell(i, MaterialId::Smoke, true);
                        continue;
                    }
                }

                // --- 3. Combustion & Explosive Reactions ---
                if (props.ignitionTempK > 0.0f) {
                    bool ignite = (T >= props.ignitionTempK) || (std::abs(m_charge[i]) > 0.72f);

                    if (mat == MaterialId::Nitro && std::abs(m_pressure[i]) > 2.2f) {
                        ignite = true;
                    }

                    if (!ignite) {
                        for (int k = 0; k < 4; ++k) {
                            const int nx = x + dx4[k];
                            const int ny = y + dy4[k];
                            if (!inBounds(nx, ny)) continue;
                            const int ni = ny * W + nx;
                            const MaterialId nm = fromIdx(m_mat[ni]);
                            if (nm == MaterialId::Fire || nm == MaterialId::Spark || nm == MaterialId::Plasma ||
                                nm == MaterialId::Lava || std::abs(m_charge[ni]) > 0.35f) {
                                ignite = true;
                                break;
                            }
                        }
                    }

                    if (ignite) {
                        if (mat == MaterialId::Nitro) {
                            if (useCont && reactedAmount < 0.999f) {
                                // Dilute fuel releases proportional expansion locally;
                                // a trace must not create a full-radius fireball.
                                m_blastDiv[i] += 6.2f * reactedAmount;
                                m_tempK[i] = std::max(T, kAmbientTempK + (1680.0f - kAmbientTempK) * reactedAmount);
                                convertCell(i, MaterialId::Fire, true);
                            } else
                                detonate(x, y, 10, 6.2f, 1680.0f);
                            continue;
                        }
                        if (mat == MaterialId::Gunpowder) {
                            m_blastDiv[i] += 3.2f * reactedAmount;
                            m_tempK[i] = (useCont && reactedAmount < 0.999f)
                                             ? std::max(T, kAmbientTempK + (1750.0f - kAmbientTempK) * reactedAmount)
                                             : 1750.0f;
                            convertCell(i, ((rnd % 5u) == 0u) ? MaterialId::Spark : MaterialId::Fire, true);
                            m_vy[i] = -1.2f;
                            m_vx[i] += static_cast<float>(static_cast<int>(rnd % 5u) - 2) * 0.45f;
                            continue;
                        }
                        if (mat == MaterialId::Methane) {
                            m_blastDiv[i] += 1.5f * reactedAmount;
                            m_tempK[i] = (useCont && reactedAmount < 0.999f)
                                             ? std::max(T, kAmbientTempK + (1650.0f - kAmbientTempK) * reactedAmount)
                                             : 1650.0f;
                            convertCell(i, MaterialId::Fire, true);
                            continue;
                        }
                        if (mat == MaterialId::Oil) {
                            const float oilPeakT = (useCont && reactedAmount < 0.999f)
                                                       ? (kAmbientTempK + (1320.0f - kAmbientTempK) * reactedAmount)
                                                       : 1320.0f;
                            m_tempK[i] = std::max(T, oilPeakT);
                            convertCell(i, MaterialId::Fire, true);
                            m_life[i] = 42.0f;
                            continue;
                        }
                        if (mat == MaterialId::Wood || mat == MaterialId::Plant) {
                            const uint32_t burnMod = (mat == MaterialId::Plant) ? 6u : 18u;
                            m_tempK[i] = std::max(T, 880.0f);
                            if ((rnd % burnMod) == 0u) {
                                convertCell(i, MaterialId::Fire, true);
                                m_life[i] = 32.0f;
                            } else if (!useCont || reactedAmount >= 0.25f) {
                                // Emit flame/smoke into an adjacent Air pixel
                                for (int k = 0; k < 4; ++k) {
                                    const int nx = x + dx4[(k + rnd) & 3];
                                    const int ny = y + dy4[(k + rnd) & 3];
                                    if (inBounds(nx, ny)) {
                                        const int ni = ny * W + nx;
                                        if (fromIdx(m_mat[ni]) == MaterialId::Air && !m_solidMask[ni]) {
                                            const bool emitSmoke = (ny < y) && ((rnd % 8u) == 0u);
                                            if (useCont)
                                                convertCell(ni, emitSmoke ? MaterialId::Smoke : MaterialId::Fire,
                                                            false);
                                            else
                                                setCell(nx, ny, emitSmoke ? MaterialId::Smoke : MaterialId::Fire);
                                            m_tempK[ni] = emitSmoke ? 520.0f : 1180.0f;
                                            m_solidMask[ni] = 1;
                                            break;
                                        }
                                    }
                                }
                            }
                            continue;
                        }
                    }
                }

                // --- 4. Acid Corrosion & Effervescent Gas Bubbles ---
                if (mat == MaterialId::Acid) {
                    for (int k = 0; k < 4; ++k) {
                        const int nx = x + dx4[(k + rnd) & 3];
                        const int ny = y + dy4[(k + rnd) & 3];
                        if (!inBounds(nx, ny)) continue;
                        const int ni = ny * W + nx;
                        if (m_solidMask[ni]) continue;
                        const MaterialId nm = fromIdx(m_mat[ni]);

                        uint32_t resist = 0;
                        if (nm == MaterialId::Plant || nm == MaterialId::Wood || nm == MaterialId::Ice)
                            resist = 4u;
                        else if (nm == MaterialId::Metal || nm == MaterialId::Stone || nm == MaterialId::Salt)
                            resist = 10u;
                        else if (nm == MaterialId::Sand)
                            resist = 22u;
                        else if (nm == MaterialId::Obsidian)
                            resist = 85u;
                        else
                            continue;

                        if ((rnd % resist) == 0u) {
                            MaterialId bubbleGas = MaterialId::Smoke;
                            if (nm == MaterialId::Ice) {
                                bubbleGas = MaterialId::Steam;
                            } else if (nm == MaterialId::Metal || nm == MaterialId::Plant || nm == MaterialId::Wood) {
                                bubbleGas = MaterialId::Methane;
                            } else {
                                bubbleGas = ((rnd & 1u) == 0u) ? MaterialId::Methane : MaterialId::Smoke;
                            }

                            if (useCont) {
                                const float targetAmt = amounts[static_cast<size_t>(nm)][ni];
                                const float corrodeAmt = std::min(targetAmt, reactedAmount);
                                if (corrodeAmt <= 0.0f) continue;
                                m_continuum->convertAmount(nm, bubbleGas, nx, ny, corrodeAmt);
                                refreshContinuumProxy(ni, &amounts);
                                m_tempK[ni] += 70.0f * corrodeAmt;
                                m_tempK[i] += 45.0f * corrodeAmt;
                                m_blastDiv[ni] += 0.12f * corrodeAmt;
                            } else {
                                convertCell(ni, bubbleGas, true);
                                m_tempK[ni] += 70.0f;
                                m_tempK[i] += 45.0f;
                                m_blastDiv[ni] += 0.12f;
                            }
                            m_vy[ni] = -0.95f;
                            m_vx[ni] = static_cast<float>(static_cast<int>((rnd >> 2) % 3u) - 1) * 0.3f;
                            m_solidMask[ni] = 1;

                            m_life[i] -= 16.0f;
                            if (m_life[i] <= 0.0f) {
                                convertCell(i, MaterialId::Smoke, true);
                            }
                            break;
                        }
                    }
                    continue;
                }

                // --- 5. Salt Dissolution & Freezing-Point Depression ---
                if (mat == MaterialId::Salt) {
                    for (int k = 0; k < 4; ++k) {
                        const int nx = x + dx4[(k + rnd) & 3];
                        const int ny = y + dy4[(k + rnd) & 3];
                        if (!inBounds(nx, ny)) continue;
                        const int ni = ny * W + nx;
                        if (m_solidMask[ni]) continue;
                        const MaterialId nm = fromIdx(m_mat[ni]);
                        if (nm == MaterialId::Water && (rnd % 5u) == 0u) {
                            if (useCont) {
                                const float waterAmt = amounts[static_cast<size_t>(MaterialId::Water)][ni];
                                const float dissolveAmt = std::min(waterAmt, reactedAmount);
                                if (dissolveAmt <= 0.0f) continue;
                                m_continuum->convertAmount(MaterialId::Water, MaterialId::SaltWater, nx, ny,
                                                           dissolveAmt);
                                m_continuum->convertAmount(MaterialId::Salt, MaterialId::Air, x, y, dissolveAmt);
                                refreshContinuumProxy(ni, &amounts);
                                cellMutated = true;
                            } else {
                                convertCell(ni, MaterialId::SaltWater, true);
                                convertCell(i, MaterialId::Air, true);
                            }
                            m_solidMask[ni] = 1;
                            break;
                        }
                        if ((nm == MaterialId::Ice || nm == MaterialId::Snow) && T > 255.0f && (rnd % 16u) == 0u) {
                            if (useCont) {
                                const float iceAmt = amounts[static_cast<size_t>(nm)][ni];
                                const float dissolveAmt = std::min(iceAmt, reactedAmount);
                                if (dissolveAmt <= 0.0f) continue;
                                m_continuum->convertAmount(nm, MaterialId::SaltWater, nx, ny, dissolveAmt);
                                m_continuum->convertAmount(MaterialId::Salt, MaterialId::Air, x, y, dissolveAmt);
                                refreshContinuumProxy(ni, &amounts);
                                cellMutated = true;
                            } else {
                                convertCell(ni, MaterialId::SaltWater, true);
                                convertCell(i, MaterialId::Air, true);
                            }
                            m_solidMask[ni] = 1;
                            break;
                        }
                    }
                    continue;
                }

                // --- 6. Plant Capillary Hydration & Organic Growth ---
                if (mat == MaterialId::Plant) {
                    if (T > 390.0f) {
                        m_life[i] = std::max(0.0f, m_life[i] - 0.6f);
                    }

                    int plantNeighbors = 0;
                    int airX = -1, airY = -1, airIdx = -1;
                    for (int k = 0; k < 4; ++k) {
                        const int nx = x + dx4[(k + rnd) & 3];
                        const int ny = y + dy4[(k + rnd) & 3];
                        if (!inBounds(nx, ny)) continue;
                        const int ni = ny * W + nx;
                        const MaterialId nm = fromIdx(m_mat[ni]);
                        if (nm == MaterialId::Water) {
                            if (m_life[i] < 6.0f) {
                                m_life[i] = 10.0f;
                                // Sparingly draw water so small pools sustain lush growth
                                if ((rnd % 8u) == 0u && !m_solidMask[ni]) {
                                    convertCell(ni, MaterialId::Air, true);
                                    m_solidMask[ni] = 1;
                                }
                            }
                        } else if (nm == MaterialId::Plant) {
                            ++plantNeighbors;
                            if (m_life[ni] - m_life[i] >= 1.5f && !m_solidMask[ni]) {
                                m_life[ni] -= 1.5f;
                                m_life[i] += 1.5f;
                            }
                        } else if (nm == MaterialId::Air && ny <= y && !m_solidMask[ni]) {
                            if (airIdx < 0 || ny < airY) {
                                airX = nx;
                                airY = ny;
                                airIdx = ni;
                            }
                        }
                    }

                    if (m_life[i] >= 4.0f && plantNeighbors <= 2 && airIdx >= 0 && (rnd % 16u) == 0u) {
                        if (m_continuum)
                            convertCell(airIdx, MaterialId::Plant, false);
                        else
                            setCell(airX, airY, MaterialId::Plant);
                        m_life[airIdx] = std::max(1.0f, m_life[i] - 3.5f);
                        m_life[i] = std::max(0.0f, m_life[i] - 3.5f);
                        m_solidMask[airIdx] = 1;
                    }
                    continue;
                }

                // --- 7. Dielectric Air Breakdown (Electrical Spark Arcing) ---
                if (props.electricalConductivity > 0.5f && std::abs(m_charge[i]) > 0.85f && (rnd % 6u) == 0u) {
                    for (int k = 0; k < 4; ++k) {
                        const int nx = x + dx4[(k + rnd) & 3];
                        const int ny = y + dy4[(k + rnd) & 3];
                        if (!inBounds(nx, ny)) continue;
                        const int ni = ny * W + nx;
                        if (fromIdx(m_mat[ni]) == MaterialId::Air && !m_solidMask[ni]) {
                            // Arc toward nearby lower-potential conductor or explosive gas
                            const int nx2 = nx + dx4[(k + rnd) & 3];
                            const int ny2 = ny + dy4[(k + rnd) & 3];
                            if (inBounds(nx2, ny2)) {
                                const int ni2 = ny2 * W + nx2;
                                const MaterialId nm2 = fromIdx(m_mat[ni2]);
                                if ((getMaterial(nm2).electricalConductivity > 0.2f &&
                                     std::abs(m_charge[i] - m_charge[ni2]) > 0.4f) ||
                                    nm2 == MaterialId::Gunpowder || nm2 == MaterialId::Methane) {
                                    if (m_continuum)
                                        convertCell(ni, MaterialId::Spark, false);
                                    else
                                        setCell(nx, ny, MaterialId::Spark);
                                    m_charge[ni] = m_charge[i] * 0.7f;
                                    m_solidMask[ni] = 1;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (useCont && cellMutated) refreshContinuumProxy(i, &amounts);
        }
    }
}

} // namespace sim
