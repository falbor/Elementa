#include "sim/ContinuumPressure.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <numeric>
#include <sstream>
#include <stdexcept>

namespace sim {

namespace {
constexpr int kChunkCount = 32;
constexpr int kChunkPad = 8;
} // namespace

ContinuumPressure::ContinuumPressure(int width, int height, ThreadPool *pool)
    : m_width(width), m_height(height), m_pool(pool) {
    if (width < 1 || height < 1 || width > 4096 || height > 4096)
        throw std::invalid_argument("Invalid pressure grid dimensions");
    const size_t n = static_cast<size_t>(width) * height;
    m_stencilIndex.resize(n);
    m_componentIndex.resize(n);
    m_coarseWeights.resize(n);
    m_pressure.resize(n);
    for (auto *field : {&m_diag, &m_rhs, &m_residual, &m_direction, &m_product})
        field->resize(n);
    m_forward.resize(n);
    m_preconditioned.resize(n);
    m_inverseDiagonal.resize(n);
    m_faceX.resize(static_cast<size_t>(width + 1) * height);
    m_faceY.resize(static_cast<size_t>(height + 1) * width);
    m_visited.resize(n);
    m_pinned.resize(n);
    m_localIndex.resize(n);
    m_rowStencilCount.resize(height);
    m_rowStencilOffset.resize(height + 1);
    m_chunkReduction.resize(kChunkCount * kChunkPad);
    m_chunkDiv.resize(kChunkCount);
    m_chunkMinDens.resize(kChunkCount);
    m_chunkMaxDens.resize(kChunkCount);
    m_chunkCount.resize(kChunkCount);
}

ProjectionResult ContinuumPressure::project(std::span<float> u, std::span<float> v, std::span<const float> volume,
                                            std::span<const float> density, std::span<const uint8_t> solid, float dt,
                                            bool closed, int maxIterations, float tolerance,
                                            std::span<const float> signedDistance) {
    const int W = m_width, H = m_height;
    const size_t n = m_pressure.size();
    if (u.size() != m_faceX.size() || v.size() != m_faceY.size() || volume.size() != n || density.size() != n ||
        solid.size() != n || !std::isfinite(dt) || dt <= 0.0f || maxIterations < 1 || !std::isfinite(tolerance) ||
        tolerance <= 0.0f || (!signedDistance.empty() && signedDistance.size() != n))
        throw std::invalid_argument("Invalid pressure fields or timestep");

    auto runRows = [&](int rowCount, auto &&fn) {
        if (m_pool && rowCount >= 16)
            m_pool->parallelFor(0, rowCount, fn);
        else
            fn(0, rowCount);
    };

    std::atomic<int> badCell{std::numeric_limits<int>::max()};
    std::atomic<bool> badDistance{false};
    std::atomic<bool> badVelocity{false};
    runRows(H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * W;
            for (int x = 0; x < W; ++x) {
                const int i = row + x;
                if (!signedDistance.empty() && !std::isfinite(signedDistance[i])) {
                    badDistance.store(true, std::memory_order_relaxed);
                    return;
                }
                if (!std::isfinite(volume[i]) || volume[i] < 0.0f || !std::isfinite(density[i]) || density[i] <= 0.0f) {
                    int prev = badCell.load(std::memory_order_relaxed);
                    while (i < prev && !badCell.compare_exchange_weak(prev, i, std::memory_order_relaxed)) {
                    }
                    return;
                }
            }
            const float *uRow = u.data() + static_cast<size_t>(y) * (W + 1);
            for (int x = 0; x <= W; ++x) {
                if (!std::isfinite(uRow[x])) {
                    badVelocity.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        }
    });
    runRows(H + 1, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const float *vRow = v.data() + static_cast<size_t>(y) * W;
            for (int x = 0; x < W; ++x) {
                if (!std::isfinite(vRow[x])) {
                    badVelocity.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        }
    });
    if (badDistance.load(std::memory_order_relaxed)) throw std::invalid_argument("Invalid free-surface distance");
    const int badIdx = badCell.load(std::memory_order_relaxed);
    if (badIdx < static_cast<int>(n)) {
        std::ostringstream message;
        message << "Invalid pressure state at cell " << badIdx << ": volume=" << volume[badIdx]
                << " density=" << density[badIdx];
        throw std::invalid_argument(message.str());
    }
    if (badVelocity.load(std::memory_order_relaxed)) throw std::invalid_argument("Invalid pressure face velocity");

    const float *__restrict sdPtr = signedDistance.empty() ? nullptr : signedDistance.data();
    auto active = [&](int i) noexcept {
        return i >= 0 && !solid[i] && volume[i] > 1e-6f && (!sdPtr || sdPtr[i] < 0.0f);
    };
    // Ghost-fluid Dirichlet boundary: pressure vanishes at the reconstructed
    // interface, not at the center of the next dry cell. Apply the same face
    // coefficient in the matrix and velocity correction to retain symmetry.
    auto surfaceCoefficient = [&](int wet, int dry) noexcept {
        if (!sdPtr) return 1.0f / density[wet];
        if (dry < 0) return 2.0f / density[wet]; // Open domain boundary lies at the face.
        const float inside = -sdPtr[wet];
        const float outside = std::max(0.0f, sdPtr[dry]);
        const float theta = std::clamp(inside / (inside + outside), 0.01f, 1.0f);
        return 1.0f / (density[wet] * theta);
    };
    auto coefficient = [&](int a, int b) noexcept {
        if ((a < 0 || b < 0) && closed) return 0.0f;
        if ((a >= 0 && solid[a]) || (b >= 0 && solid[b])) return 0.0f;
        const bool aa = active(a), ab = active(b);
        if (aa && ab) return 2.0f / (density[a] + density[b]);
        if (aa) return surfaceCoefficient(a, b);
        if (ab) return surfaceCoefficient(b, a);
        return 0.0f;
    };
    auto blocked = [&](int a, int b) noexcept {
        return ((a < 0 || b < 0) && closed) || (a >= 0 && solid[a]) || (b >= 0 && solid[b]);
    };
    runRows(H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * W;
            const int fRow = y * (W + 1);
            for (int x = 0; x <= W; ++x) {
                const int a = x > 0 ? row + x - 1 : -1, b = x < W ? row + x : -1;
                const int f = fRow + x;
                m_faceX[f] = coefficient(a, b);
                if (blocked(a, b)) u[f] = 0.0f;
            }
        }
    });
    runRows(H + 1, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int fRow = y * W;
            for (int x = 0; x < W; ++x) {
                const int a = y > 0 ? (y - 1) * W + x : -1, b = y < H ? y * W + x : -1;
                const int f = fRow + x;
                m_faceY[f] = coefficient(a, b);
                if (blocked(a, b)) v[f] = 0.0f;
            }
        }
    });

    auto divergence = [&](int x, int y) noexcept {
        return u[y * (W + 1) + x + 1] - u[y * (W + 1) + x] + v[(y + 1) * W + x] - v[y * W + x];
    };

    ProjectionResult result;
    const int chunks = (m_pool && H >= kChunkCount) ? kChunkCount : 1;
    auto setupChunk = [&](int c0, int c1) {
        for (int c = c0; c < c1; ++c) {
            const int y0 = (c * H) / chunks;
            const int y1 = ((c + 1) * H) / chunks;
            float minD = std::numeric_limits<float>::max(), maxD = 0.0f;
            double divSum = 0.0;
            int cnt = 0;
            for (int y = y0; y < y1; ++y) {
                int rowCount = 0;
                const int row = y * W;
                const int fxRow = y * (W + 1);
                for (int x = 0; x < W; ++x) {
                    const int i = row + x;
                    const bool act = active(i);
                    const float diag =
                        act ? m_faceX[fxRow + x] + m_faceX[fxRow + x + 1] + m_faceY[i] + m_faceY[i + W] : 0.0f;
                    m_diag[i] = diag;
                    const float d = act ? divergence(x, y) : 0.0f;
                    if (act) {
                        minD = std::min(minD, density[i]);
                        maxD = std::max(maxD, density[i]);
                        divSum += static_cast<double>(d) * d;
                        ++cnt;
                    }
                    const float rhs = diag > 0.0f ? -d / dt : 0.0f;
                    m_rhs[i] = rhs;
                    m_residual[i] = m_direction[i] = rhs;
                    m_pressure[i] = 0.0;
                    m_forward[i] = 0.0f;
                    m_preconditioned[i] = 0.0f;
                    m_inverseDiagonal[i] = 0.0f;
                    m_stencilIndex[i] = -1;
                    m_visited[i] = 0;
                    m_pinned[i] = 0;
                    m_componentIndex[i] = -1;
                    if (diag > 0.0f) ++rowCount;
                }
                m_rowStencilCount[y] = rowCount;
            }
            m_chunkMinDens[c] = minD;
            m_chunkMaxDens[c] = maxD;
            m_chunkDiv[c] = divSum;
            m_chunkCount[c] = cnt;
        }
    };
    if (chunks > 1)
        m_pool->parallelFor(0, chunks, setupChunk);
    else
        setupChunk(0, chunks);

    int count = 0;
    float minimumDensity = std::numeric_limits<float>::max(), maximumDensity = 0.0f;
    for (int c = 0; c < chunks; ++c) {
        minimumDensity = std::min(minimumDensity, m_chunkMinDens[c]);
        maximumDensity = std::max(maximumDensity, m_chunkMaxDens[c]);
        result.divergenceBefore += m_chunkDiv[c];
        count += m_chunkCount[c];
    }

    int totalStencils = 0;
    for (int y = 0; y < H; ++y) {
        m_rowStencilOffset[y] = totalStencils;
        totalStencils += m_rowStencilCount[y];
    }
    m_rowStencilOffset[H] = totalStencils;
    m_stencils.resize(static_cast<size_t>(totalStencils));

    runRows(H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            if (m_rowStencilCount[y] == 0) continue;
            int writeIdx = m_rowStencilOffset[y];
            const int row = y * W;
            const int fxRow = y * (W + 1);
            for (int x = 0; x < W; ++x) {
                const int i = row + x;
                const float diag = m_diag[i];
                if (diag > 0.0f) {
                    m_stencilIndex[i] = writeIdx;
                    m_stencils[writeIdx++] = {i,
                                              x > 0 ? i - 1 : 0,
                                              x + 1 < W ? i + 1 : 0,
                                              y > 0 ? i - W : 0,
                                              y + 1 < H ? i + W : 0,
                                              diag,
                                              x > 0 ? m_faceX[fxRow + x] : 0.0f,
                                              x + 1 < W ? m_faceX[fxRow + x + 1] : 0.0f,
                                              y > 0 ? m_faceY[i] : 0.0f,
                                              y + 1 < H ? m_faceY[i + W] : 0.0f};
                }
            }
        }
    });

    // A completely enclosed component has a Neumann nullspace. Remove its
    // tiny floating-point RHS imbalance and pin one pressure reference, rather
    // than allowing CG to amplify the constant mode on large sealed tanks.
    m_componentSizes.clear();
    for (const auto &seed : m_stencils) {
        if (m_visited[seed.i]) continue;
        const int componentId = result.components++;
        m_component.clear();
        m_component.push_back(seed.i);
        m_visited[seed.i] = 1;
        bool grounded = false;
        double sum = 0.0;
        for (size_t k = 0; k < m_component.size(); ++k) {
            const int i = m_component[k], x = i % W, y = i / W;
            m_componentIndex[i] = componentId;
            sum += m_rhs[i];
            auto neighbor = [&](int j, float coeff) {
                if (coeff <= 0.0f) return;
                if (m_diag[j] == 0.0f) {
                    grounded = true;
                    return;
                }
                if (!m_visited[j]) {
                    m_visited[j] = 1;
                    m_component.push_back(j);
                }
            };
            if (x > 0)
                neighbor(i - 1, m_faceX[y * (W + 1) + x]);
            else if (!closed)
                grounded = true;
            if (x + 1 < W)
                neighbor(i + 1, m_faceX[y * (W + 1) + x + 1]);
            else if (!closed)
                grounded = true;
            if (y > 0)
                neighbor(i - W, m_faceY[y * W + x]);
            else if (!closed)
                grounded = true;
            if (y + 1 < H)
                neighbor(i + W, m_faceY[(y + 1) * W + x]);
            else if (!closed)
                grounded = true;
        }
        m_componentSizes.push_back(static_cast<int>(m_component.size()));
        if (!grounded) {
            const float mean = static_cast<float>(sum / m_component.size());
            for (int i : m_component)
                m_rhs[i] -= mean;
            m_pinned[m_component.front()] = 1;
            m_rhs[m_component.front()] = 0.0f;
        }
    }

    const int S = totalStencils;
    const int sChunks = (m_pool && S >= kChunkCount * 64) ? kChunkCount : 1;
    auto pinChunk = [&](int c0, int c1) {
        for (int c = c0; c < c1; ++c) {
            const int k0 = (c * S) / sChunks;
            const int k1 = ((c + 1) * S) / sChunks;
            double localNorm = 0.0;
            for (int k = k0; k < k1; ++k) {
                auto &s = m_stencils[k];
                if (m_pinned[s.i]) {
                    m_pressure[s.i] = 0.0;
                    s.diagonal = 1.0f;
                    s.l = s.r = s.u = s.d = 0.0f;
                } else {
                    if (m_pinned[s.left]) s.l = 0.0f;
                    if (m_pinned[s.right]) s.r = 0.0f;
                    if (m_pinned[s.up]) s.u = 0.0f;
                    if (m_pinned[s.down]) s.d = 0.0f;
                }
                const float r = m_rhs[s.i];
                m_direction[s.i] = m_residual[s.i] = r;
                localNorm += static_cast<double>(r) * r;
            }
            m_chunkReduction[c * kChunkPad] = localNorm;
        }
    };
    if (sChunks > 1)
        m_pool->parallelFor(0, sChunks, pinChunk);
    else
        pinChunk(0, sChunks);

    double norm = 0.0;
    for (int c = 0; c < sChunks; ++c)
        norm += m_chunkReduction[c * kChunkPad];
    const double target = std::max(1e-24, norm * tolerance * tolerance);

    // Modified incomplete Cholesky MIC(0), with the dropped off-diagonal
    // contributions added to the diagonal (Bridson, Fluid Simulation Notes).
    // The pressure tolerance and the projected matrix are unchanged.
    constexpr float tau = 0.97f;
    const bool highContrast = maximumDensity > 4.0f * minimumDensity && S >= 4096;
    if (highContrast) {
        runRows(S, [&](int k0, int k1) {
            for (int k = k0; k < k1; ++k) {
                const auto &s = m_stencils[k];
                m_inverseDiagonal[s.i] = 1.7f / s.diagonal;
            }
        });
    } else {
        for (const auto &s : m_stencils) {
            const float invL = m_inverseDiagonal[s.left], invU = m_inverseDiagonal[s.up];
            const float left = s.l * invL, up = s.u * invU;
            const int li = m_stencilIndex[s.left], ui = m_stencilIndex[s.up];
            const float crossL = li >= 0 ? m_stencils[li].d : 0.0f;
            const float crossU = ui >= 0 ? m_stencils[ui].r : 0.0f;
            float e =
                s.diagonal - left * left - up * up - tau * (s.l * crossL * invL * invL + s.u * crossU * invU * invU);
            if (e < 0.25f * s.diagonal) e = s.diagonal;
            m_inverseDiagonal[s.i] = 1.0f / std::sqrt(e);
        }
    }

    // Exact Galerkin solve on a small bilinear coarse space. The basis spans
    // smooth pressure modes across an entire tank; MIC resolves local error.
    // Ac = P^T A P, so adding this correction preserves PCG symmetry.
    m_coarseCount = 0;
    const int sizeableComponents = static_cast<int>(
        std::count_if(m_componentSizes.begin(), m_componentSizes.end(), [](int size) { return size >= 1024; }));
    // Keep the coarse solve for one dominant tank; tiny satellite droplets
    // do not provide enough parallel work to compensate for losing it.
    const bool islandSolve = m_pool && m_pool->totalThreads() > 1 && sizeableComponents >= 2 && S >= 4096;

    if (!islandSolve && !highContrast && S >= 4096) {
        m_coarseCells.clear();
        m_eligible.clear();
        for (int c = 0; c < result.components; ++c)
            if (m_componentSizes[c] >= 1024) m_eligible.push_back(c);
        std::sort(m_eligible.begin(), m_eligible.end(),
                  [&](int a, int b) { return m_componentSizes[a] > m_componentSizes[b]; });
        if (m_eligible.size() > 16) m_eligible.resize(16);
        m_componentRank.assign(result.components, -1);
        for (size_t k = 0; k < m_eligible.size(); ++k)
            m_componentRank[m_eligible[k]] = static_cast<int>(k);
        for (const auto &s : m_stencils)
            if (m_componentRank[m_componentIndex[s.i]] >= 0) m_coarseCells.push_back(s.i);

        if (!m_coarseCells.empty()) {
            for (int blockSize = 16;; blockSize *= 2) {
                const int cw = (W - 1 + blockSize - 1) / blockSize + 1;
                const int ch = (H - 1 + blockSize - 1) / blockSize + 1;
                m_coarseNodes.assign(static_cast<size_t>(cw) * ch * m_eligible.size(), -1);
                m_coarseCount = 0;
                for (int i : m_coarseCells) {
                    const int x = i % W, y = i / W;
                    const double fx = static_cast<double>(x % blockSize) / blockSize;
                    const double fy = static_cast<double>(y % blockSize) / blockSize;
                    auto &row = m_coarseWeights[i];
                    for (int k = 0; k < 4; ++k) {
                        const int dx = k & 1, dy = k >> 1;
                        row.weight[k] = (dx ? fx : 1.0 - fx) * (dy ? fy : 1.0 - fy);
                        row.node[k] = 0;
                        if (row.weight[k] == 0.0) continue;
                        const int node = m_componentRank[m_componentIndex[i]] * cw * ch + (y / blockSize + dy) * cw +
                                         x / blockSize + dx;
                        if (m_coarseNodes[node] < 0) m_coarseNodes[node] = m_coarseCount++;
                        row.node[k] = m_coarseNodes[node];
                    }
                }
                if (m_coarseCount <= 128) break;
            }
            const int C = m_coarseCount;
            m_coarseFactor.assign(static_cast<size_t>(C) * C, 0.0);
            auto energy = [&](int i, int j, double coeff) {
                if (coeff == 0.0) return;
                int node[8], ncount = 0;
                double weight[8]{};
                auto add = [&](int cell, double sign) {
                    const auto &row = m_coarseWeights[cell];
                    for (int k = 0; k < 4; ++k) {
                        if (row.weight[k] == 0.0) continue;
                        int p = 0;
                        while (p < ncount && node[p] != row.node[k])
                            ++p;
                        if (p == ncount) node[ncount++] = row.node[k];
                        weight[p] += sign * row.weight[k];
                    }
                };
                add(i, 1.0);
                if (j >= 0) add(j, -1.0);
                for (int p = 0; p < ncount; ++p)
                    for (int q = 0; q < ncount; ++q)
                        m_coarseFactor[node[p] * C + node[q]] += coeff * weight[p] * weight[q];
            };
            for (int i : m_coarseCells) {
                const auto &s = m_stencils[m_stencilIndex[i]];
                energy(s.i, -1, s.diagonal - (s.l + s.r + s.u + s.d));
                auto face = [&](int j, float coeff) {
                    if (m_stencilIndex[j] < 0)
                        energy(s.i, -1, coeff);
                    else if (s.i < j)
                        energy(s.i, j, coeff);
                };
                face(s.left, s.l);
                face(s.right, s.r);
                face(s.up, s.u);
                face(s.down, s.d);
            }
            double diagonalSum = 0.0;
            for (int i = 0; i < C; ++i)
                diagonalSum += m_coarseFactor[i * C + i];
            // Thin fluid regions can make coarse basis columns dependent. A tiny
            // regularization affects only the preconditioner, never the fine solve.
            const double regularization = diagonalSum / C * 1e-8;
            for (int i = 0; i < C; ++i)
                m_coarseFactor[i * C + i] += regularization;
            for (int i = 0; i < C && m_coarseCount != 0; ++i)
                for (int j = 0; j <= i; ++j) {
                    double value = m_coarseFactor[i * C + j];
                    for (int k = 0; k < j; ++k)
                        value -= m_coarseFactor[i * C + k] * m_coarseFactor[j * C + k];
                    if (i == j) {
                        if (!(value > diagonalSum / C * 1e-6)) {
                            m_coarseCount = 0;
                            break;
                        }
                        m_coarseFactor[i * C + j] = std::sqrt(value);
                    } else
                        m_coarseFactor[i * C + j] = value / m_coarseFactor[j * C + j];
                }
            m_coarseRhs.resize(C);
            m_coarseSolution.resize(C);
        }
    }

    if (S == 0) {
        result.converged = true;
    } else if (islandSolve) {
        // Disconnected pressure domains form independent diagonal blocks.
        // Solve each block to its own relative tolerance, and stop visiting
        // it as soon as it converges. Large blocks are scheduled first.
        const int numComp = result.components;
        m_islandOffset.resize(numComp);
        m_islandWrite.resize(numComp);
        m_islandOrder.resize(numComp);
        m_islandIterations.assign(numComp, 0);
        m_islandConverged.assign(numComp, 0);
        m_sliceOffset.resize(numComp);
        m_islandCells.resize(S);

        int cellCursor = 0;
        int sliceCursor = 0;
        for (int c = 0; c < numComp; ++c) {
            m_islandOffset[c] = cellCursor;
            m_islandWrite[c] = cellCursor;
            cellCursor += m_componentSizes[c];
            m_sliceOffset[c] = sliceCursor;
            // Pad each slice by 16 elements for a zero sentinel and cacheline isolation.
            sliceCursor += m_componentSizes[c] + 16;
        }
        for (int k = 0; k < S; ++k) {
            const int c = m_componentIndex[m_stencils[k].i];
            const int pos = m_islandWrite[c]++;
            m_islandCells[pos] = k;
            m_localIndex[m_stencils[k].i] = pos - m_islandOffset[c];
        }
        std::iota(m_islandOrder.begin(), m_islandOrder.end(), 0);
        std::sort(m_islandOrder.begin(), m_islandOrder.end(),
                  [&](int a, int b) { return m_componentSizes[a] > m_componentSizes[b]; });

        m_rows.resize(sliceCursor);
        m_cResidual.resize(sliceCursor);
        m_cDirection.resize(sliceCursor);
        m_cProduct.resize(sliceCursor);
        m_cForward.resize(sliceCursor);
        m_cPreconditioned.resize(sliceCursor);
        m_cPressure.resize(sliceCursor);

        std::atomic<int> nextIsland{0};
        auto solveIsland = [&](int c) {
            const int cellBase = m_islandOffset[c];
            const int sliceBase = m_sliceOffset[c];
            const int icount = m_componentSizes[c];
            CompactRow *__restrict rows = m_rows.data() + sliceBase;
            float *__restrict residual = m_cResidual.data() + sliceBase;
            float *__restrict direction = m_cDirection.data() + sliceBase;
            float *__restrict product = m_cProduct.data() + sliceBase;
            float *__restrict forward = m_cForward.data() + sliceBase;
            float *__restrict preconditioned = m_cPreconditioned.data() + sliceBase;
            double *__restrict pressure = m_cPressure.data() + sliceBase;

            residual[icount] = 0.0f;
            direction[icount] = 0.0f;
            forward[icount] = 0.0f;
            preconditioned[icount] = 0.0f;

            double localNorm = 0.0;
            for (int k = 0; k < icount; ++k) {
                const auto &s = m_stencils[m_islandCells[cellBase + k]];
                const float inverse = m_inverseDiagonal[s.i];
                rows[k] = {s.l != 0.0f && m_stencilIndex[s.left] >= 0 ? m_localIndex[s.left] : icount,
                           s.r != 0.0f && m_stencilIndex[s.right] >= 0 ? m_localIndex[s.right] : icount,
                           s.u != 0.0f && m_stencilIndex[s.up] >= 0 ? m_localIndex[s.up] : icount,
                           s.d != 0.0f && m_stencilIndex[s.down] >= 0 ? m_localIndex[s.down] : icount,
                           s.diagonal - (s.l + s.r + s.u + s.d),
                           s.l,
                           s.r,
                           s.u,
                           s.d,
                           highContrast ? s.l : s.l * m_inverseDiagonal[s.left],
                           highContrast ? s.u : s.u * m_inverseDiagonal[s.up],
                           highContrast ? s.r : s.r * inverse,
                           highContrast ? s.d : s.d * inverse,
                           inverse,
                           highContrast ? s.diagonal : 1.0f};
                residual[k] = m_residual[s.i];
                pressure[k] = 0.0;
                localNorm += static_cast<double>(residual[k]) * residual[k];
            }
            auto localPrecondition = [&]() {
                for (int k = 0; k < icount; ++k) {
                    const auto &s = rows[k];
                    forward[k] = (residual[k] + s.forwardL * forward[s.left] + s.forwardU * forward[s.up]) * s.inverse;
                }
                double value = 0.0;
                for (int k = icount - 1; k >= 0; --k) {
                    const auto &s = rows[k];
                    preconditioned[k] = (s.center * forward[k] + s.backwardR * preconditioned[s.right] +
                                         s.backwardD * preconditioned[s.down]) *
                                        s.inverse;
                    value += static_cast<double>(residual[k]) * preconditioned[k];
                }
                return value;
            };
            const double localTarget = std::max(1e-24, localNorm * tolerance * tolerance);
            double rz = localPrecondition();
            std::copy_n(preconditioned, icount, direction);
            for (int iter = 0; iter < maxIterations && localNorm > localTarget; ++iter) {
                double dot = 0.0;
                for (int k = 0; k < icount; ++k) {
                    const auto &s = rows[k];
                    const double center = direction[k];
                    const double value = s.anchor * center + s.l * (center - direction[s.left]) +
                                         s.r * (center - direction[s.right]) + s.u * (center - direction[s.up]) +
                                         s.d * (center - direction[s.down]);
                    product[k] = static_cast<float>(value);
                    dot += center * value;
                }
                if (!(dot > 0.0)) break;
                const float alpha = static_cast<float>(rz / dot);
                localNorm = 0.0;
                for (int k = 0; k < icount; ++k) {
                    pressure[k] += alpha * direction[k];
                    residual[k] -= alpha * product[k];
                    localNorm += static_cast<double>(residual[k]) * residual[k];
                }
                m_islandIterations[c] = iter + 1;
                if (localNorm <= localTarget) break;
                const double nextRz = localPrecondition();
                const float beta = static_cast<float>(nextRz / rz);
                for (int k = 0; k < icount; ++k)
                    direction[k] = preconditioned[k] + beta * direction[k];
                rz = nextRz;
            }
            for (int k = 0; k < icount; ++k)
                m_pressure[m_stencils[m_islandCells[cellBase + k]].i] = pressure[k];
            m_islandConverged[c] = localNorm <= localTarget;
        };
        const int poolRange = std::max(16, static_cast<int>(m_pool->totalThreads()));
        m_pool->parallelFor(0, poolRange, [&](int, int) {
            for (;;) {
                const int job = nextIsland.fetch_add(1, std::memory_order_relaxed);
                if (job >= numComp) break;
                solveIsland(m_islandOrder[job]);
            }
        });
        result.iterations = *std::max_element(m_islandIterations.begin(), m_islandIterations.end());
        result.converged =
            std::all_of(m_islandConverged.begin(), m_islandConverged.end(), [](uint8_t value) { return value != 0; });
        result.parallelComponents = numComp;
    } else {
        // Remap global unknowns into contiguous local storage [0..S-1] with zero sentinel at S.
        m_rows.resize(S);
        m_cResidual.resize(S + 1);
        m_cDirection.resize(S + 1);
        m_cProduct.resize(S);
        m_cForward.resize(S + 1);
        m_cPreconditioned.resize(S + 1);
        m_cPressure.resize(S);

        m_cResidual[S] = 0.0f;
        m_cDirection[S] = 0.0f;
        m_cForward[S] = 0.0f;
        m_cPreconditioned[S] = 0.0f;

        runRows(S, [&](int k0, int k1) {
            for (int k = k0; k < k1; ++k)
                m_localIndex[m_stencils[k].i] = k;
        });
        runRows(S, [&](int k0, int k1) {
            for (int k = k0; k < k1; ++k) {
                const auto &s = m_stencils[k];
                const float inverse = m_inverseDiagonal[s.i];
                m_rows[k] = {s.l != 0.0f && m_stencilIndex[s.left] >= 0 ? m_localIndex[s.left] : S,
                             s.r != 0.0f && m_stencilIndex[s.right] >= 0 ? m_localIndex[s.right] : S,
                             s.u != 0.0f && m_stencilIndex[s.up] >= 0 ? m_localIndex[s.up] : S,
                             s.d != 0.0f && m_stencilIndex[s.down] >= 0 ? m_localIndex[s.down] : S,
                             s.diagonal - (s.l + s.r + s.u + s.d),
                             s.l,
                             s.r,
                             s.u,
                             s.d,
                             highContrast ? s.l : s.l * m_inverseDiagonal[s.left],
                             highContrast ? s.u : s.u * m_inverseDiagonal[s.up],
                             highContrast ? s.r : s.r * inverse,
                             highContrast ? s.d : s.d * inverse,
                             inverse,
                             highContrast ? s.diagonal : 1.0f};
                m_cResidual[k] = m_residual[s.i];
                m_cPressure[k] = 0.0;
            }
        });
        if (m_coarseCount > 0) {
            m_cCoarseEntries.resize(m_coarseCells.size());
            for (size_t idx = 0; idx < m_coarseCells.size(); ++idx) {
                const int gi = m_coarseCells[idx];
                m_cCoarseEntries[idx] = {m_localIndex[gi], m_coarseWeights[gi]};
            }
        }

        const CompactRow *__restrict rows = m_rows.data();
        const float *__restrict residual = m_cResidual.data();
        float *__restrict direction = m_cDirection.data();
        float *__restrict product = m_cProduct.data();
        float *__restrict forward = m_cForward.data();
        float *__restrict preconditioned = m_cPreconditioned.data();
        double *__restrict pressure = m_cPressure.data();

        auto precondition = [&]() {
            for (int k = 0; k < S; ++k) {
                const auto &s = rows[k];
                forward[k] = (residual[k] + s.forwardL * forward[s.left] + s.forwardU * forward[s.up]) * s.inverse;
            }
            double value = 0.0;
            for (int k = S - 1; k >= 0; --k) {
                const auto &s = rows[k];
                preconditioned[k] = (s.center * forward[k] + s.backwardR * preconditioned[s.right] +
                                     s.backwardD * preconditioned[s.down]) *
                                    s.inverse;
                value += static_cast<double>(residual[k]) * preconditioned[k];
            }
            const int C = m_coarseCount;
            if (C > 0) {
                std::fill(m_coarseRhs.begin(), m_coarseRhs.end(), 0.0);
                for (const auto &ce : m_cCoarseEntries) {
                    const float rk = residual[ce.compact];
                    for (int k = 0; k < 4; ++k)
                        m_coarseRhs[ce.weights.node[k]] += ce.weights.weight[k] * rk;
                }
                for (int i = 0; i < C; ++i) {
                    double sum = m_coarseRhs[i];
                    for (int j = 0; j < i; ++j)
                        sum -= m_coarseFactor[i * C + j] * m_coarseSolution[j];
                    m_coarseSolution[i] = sum / m_coarseFactor[i * C + i];
                }
                for (int i = C - 1; i >= 0; --i) {
                    double sum = m_coarseSolution[i];
                    for (int j = i + 1; j < C; ++j)
                        sum -= m_coarseFactor[j * C + i] * m_coarseSolution[j];
                    m_coarseSolution[i] = sum / m_coarseFactor[i * C + i];
                }
                for (const auto &ce : m_cCoarseEntries) {
                    double correction = 0.0;
                    for (int k = 0; k < 4; ++k)
                        correction += ce.weights.weight[k] * m_coarseSolution[ce.weights.node[k]];
                    const float before = preconditioned[ce.compact];
                    preconditioned[ce.compact] += static_cast<float>(correction);
                    value += static_cast<double>(residual[ce.compact]) * (preconditioned[ce.compact] - before);
                }
            }
            return value;
        };

        const int cgChunks = (m_pool && S >= 16384) ? kChunkCount : 1;
        double rz = precondition();
        std::copy_n(preconditioned, S, direction);

        for (int iter = 0; iter < maxIterations && norm > target; ++iter) {
            double dot = 0.0;
            if (cgChunks > 1) {
                m_pool->parallelFor(0, cgChunks, [&](int c0, int c1) {
                    for (int c = c0; c < c1; ++c) {
                        const int k0 = (c * S) / cgChunks;
                        const int k1 = ((c + 1) * S) / cgChunks;
                        double localDot = 0.0;
                        for (int k = k0; k < k1; ++k) {
                            const auto &s = rows[k];
                            const double center = direction[k];
                            const double value = s.anchor * center + s.l * (center - direction[s.left]) +
                                                 s.r * (center - direction[s.right]) +
                                                 s.u * (center - direction[s.up]) + s.d * (center - direction[s.down]);
                            product[k] = static_cast<float>(value);
                            localDot += center * value;
                        }
                        m_chunkReduction[c * kChunkPad] = localDot;
                    }
                });
                for (int c = 0; c < cgChunks; ++c)
                    dot += m_chunkReduction[c * kChunkPad];
            } else {
                for (int k = 0; k < S; ++k) {
                    const auto &s = rows[k];
                    const double center = direction[k];
                    const double value = s.anchor * center + s.l * (center - direction[s.left]) +
                                         s.r * (center - direction[s.right]) + s.u * (center - direction[s.up]) +
                                         s.d * (center - direction[s.down]);
                    product[k] = static_cast<float>(value);
                    dot += center * value;
                }
            }
            if (!(dot > 0.0)) break;
            const float alpha = static_cast<float>(rz / dot);
            double nextNorm = 0.0;
            if (cgChunks > 1) {
                m_pool->parallelFor(0, cgChunks, [&](int c0, int c1) {
                    for (int c = c0; c < c1; ++c) {
                        const int k0 = (c * S) / cgChunks;
                        const int k1 = ((c + 1) * S) / cgChunks;
                        double localNorm = 0.0;
                        for (int k = k0; k < k1; ++k) {
                            pressure[k] += alpha * direction[k];
                            const float r = m_cResidual[k] - alpha * product[k];
                            m_cResidual[k] = r;
                            localNorm += static_cast<double>(r) * r;
                        }
                        m_chunkReduction[c * kChunkPad] = localNorm;
                    }
                });
                for (int c = 0; c < cgChunks; ++c)
                    nextNorm += m_chunkReduction[c * kChunkPad];
            } else {
                for (int k = 0; k < S; ++k) {
                    pressure[k] += alpha * direction[k];
                    const float r = m_cResidual[k] - alpha * product[k];
                    m_cResidual[k] = r;
                    nextNorm += static_cast<double>(r) * r;
                }
            }
            result.iterations = iter + 1;
            norm = nextNorm;
            if (norm <= target) break;
            const double nextRz = precondition();
            const float beta = static_cast<float>(nextRz / rz);
            if (cgChunks > 1) {
                m_pool->parallelFor(0, cgChunks, [&](int c0, int c1) {
                    for (int c = c0; c < c1; ++c) {
                        const int k0 = (c * S) / cgChunks;
                        const int k1 = ((c + 1) * S) / cgChunks;
                        for (int k = k0; k < k1; ++k)
                            direction[k] = preconditioned[k] + beta * direction[k];
                    }
                });
            } else {
                for (int k = 0; k < S; ++k)
                    direction[k] = preconditioned[k] + beta * direction[k];
            }
            rz = nextRz;
        }
        runRows(S, [&](int k0, int k1) {
            for (int k = k0; k < k1; ++k)
                m_pressure[m_stencils[k].i] = pressure[k];
        });
        result.converged = norm <= target;
    }

    result.coarseNodes = m_coarseCount;
    auto p = [&](int i) noexcept { return active(i) ? m_pressure[i] : 0.0; };
    runRows(H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int row = y * W;
            const int fxRow = y * (W + 1);
            for (int x = 0; x <= W; ++x) {
                const int f = fxRow + x;
                u[f] -= dt * m_faceX[f] * static_cast<float>(p(x < W ? row + x : -1) - p(x > 0 ? row + x - 1 : -1));
            }
        }
    });
    runRows(H + 1, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int fRow = y * W;
            for (int x = 0; x < W; ++x) {
                const int f = fRow + x;
                v[f] -=
                    dt * m_faceY[f] * static_cast<float>(p(y < H ? y * W + x : -1) - p(y > 0 ? (y - 1) * W + x : -1));
            }
        }
    });

    if (chunks > 1) {
        m_pool->parallelFor(0, chunks, [&](int c0, int c1) {
            for (int c = c0; c < c1; ++c) {
                const int y0 = (c * H) / chunks;
                const int y1 = ((c + 1) * H) / chunks;
                double localDiv = 0.0;
                for (int y = y0; y < y1; ++y) {
                    const int row = y * W;
                    for (int x = 0; x < W; ++x)
                        if (active(row + x)) {
                            const double d = divergence(x, y);
                            localDiv += d * d;
                        }
                }
                m_chunkDiv[c] = localDiv;
            }
        });
        for (int c = 0; c < chunks; ++c)
            result.divergenceAfter += m_chunkDiv[c];
    } else {
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                if (active(y * W + x)) {
                    const double d = divergence(x, y);
                    result.divergenceAfter += d * d;
                }
    }
    if (count > 0) {
        result.divergenceBefore = std::sqrt(result.divergenceBefore / count);
        result.divergenceAfter = std::sqrt(result.divergenceAfter / count);
    }
    return result;
}

} // namespace sim
