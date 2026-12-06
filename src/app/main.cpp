#ifdef ELEMENTA_WITH_GUI
#include "GlMomentum.hpp"
#include "GlShaderPipeline.hpp"
#include "SdlApp.hpp"
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#endif
#include "AppState.hpp"
#include "sim/MaterialOptics.hpp"
#include "sim/SimWorld.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace {

bool parseIntStrict(const char *str, int &out) noexcept {
    if (!str || str[0] == '\0') return false;
    const char *end = str + std::strlen(str);
    int val = 0;
    const auto [ptr, ec] = std::from_chars(str, end, val);
    if (ec != std::errc{} || ptr != end) return false;
    out = val;
    return true;
}

bool parsePreset(std::string_view s, sim::PresetId &out) noexcept {
    if (s == "lab" || s == "laboratorio") {
        out = sim::PresetId::Laboratory;
        return true;
    }
    if (s == "volcano" || s == "vulcano") {
        out = sim::PresetId::Volcano;
        return true;
    }
    if (s == "hydro" || s == "idrodinamica") {
        out = sim::PresetId::Hydrodynamics;
        return true;
    }
    if (s == "explosives" || s == "esplosivi") {
        out = sim::PresetId::Explosives;
        return true;
    }
    if (s == "electric" || s == "elettrico") {
        out = sim::PresetId::ElectricGrid;
        return true;
    }
    if (s == "zerog" || s == "orbita") {
        out = sim::PresetId::ZeroGOrb;
        return true;
    }
    return false;
}

bool parseView(std::string_view s, sim::ViewMode &out) noexcept {
    if (s == "physical" || s == "fisico") {
        out = sim::ViewMode::Physical;
        return true;
    }
    if (s == "thermal" || s == "termico") {
        out = sim::ViewMode::Thermal;
        return true;
    }
    if (s == "pressure" || s == "pressione") {
        out = sim::ViewMode::Pressure;
        return true;
    }
    if (s == "velocity" || s == "velocita") {
        out = sim::ViewMode::Velocity;
        return true;
    }
    if (s == "light" || s == "luce") {
        out = sim::ViewMode::EnergyLight;
        return true;
    }
    return false;
}

void printUsage() {
    std::cout << "Simulatore Fisico di Particelle 2D Per-Pixel (C++20)\n"
              << "Uso:\n"
              << "  pixel_sim [opzioni]\n\n"
              << "Opzioni:\n"
              << "  --width <N>               Larghezza griglia in pixel (32..4096, default: 480)\n"
              << "  --height <N>              Altezza griglia in pixel (32..4096, default: 270)\n"
              << "  --preset <nome>           lab | volcano | hydro | explosives | electric | zerog\n"
              << "  --view <modo>             physical | thermal | pressure | velocity | light\n"
              << "  --benchmark [ticks]       Esegue N tick headless e stampa metriche (default: 100)\n"
              << "  --dump-ppm <ticks> <file> Esegue N tick e salva immagine PPM per ispezione\n"
              << "  --threads <N>             Numero thread simulazione (0 = auto)\n"
              << "  --continuum               Fluidi continui (predefinito)\n"
              << "  --legacy-particles        Modello a particelle per confronto/debug\n"
              << "  --dump-gpu-ppm <N> <file> Esporta la vista fisica prodotta dalla GPU\n"
              << "  --test-app                Verifica logica UI/coordinate/strumenti/ottica (headless)\n"
              << "  --test-gpu-pipeline       Verifica shader GL3, FBO, continuum/legacy e PPM\n"
              << "  --test-gpu-momentum       Verifica numerica e tempi del moto GPU\n"
              << "  --test-gpu-world          Verifica i sei preset con fisica GPU\n"
              << "  --gpu-fluid               Usa il moto GPU anche nei benchmark\n"
              << "  --cpu-fluid               Disabilita il moto GPU per confronto\n"
              << "  --help                    Mostra questo messaggio\n";
}

int runAppSelfTest() {
    using namespace sim::app;
    const UiRect rect{100.0f, 50.0f, 580.0f, 320.0f};
    int sx = -1, sy = -1;
    if (screenToSim(rect, 480, 270, 99.9f, 50.0f, sx, sy)) {
        std::cerr << "FAIL: screenToSim accepted out-of-bounds point\n";
        return 1;
    }
    if (!screenToSim(rect, 480, 270, 100.0f, 50.0f, sx, sy) || sx != 0 || sy != 0) {
        std::cerr << "FAIL: screenToSim top-left mapping\n";
        return 1;
    }
    if (!screenToSim(rect, 480, 270, 579.9f, 319.9f, sx, sy) || sx != 479 || sy != 269) {
        std::cerr << "FAIL: screenToSim bottom-right mapping\n";
        return 1;
    }
    if (!screenToSimClamped(rect, 480, 270, -50.0f, 999.0f, sx, sy) || sx != 0 || sy != 269) {
        std::cerr << "FAIL: screenToSimClamped\n";
        return 1;
    }
    float px = 0.0f, py = 0.0f;
    simToScreenCenter(rect, 480, 270, 0, 0, px, py);
    if (std::abs(px - 100.5f) > 1e-4f || std::abs(py - 50.5f) > 1e-4f) {
        std::cerr << "FAIL: simToScreenCenter\n";
        return 1;
    }
    StatusBannerState banner;
    if (banner.isActive()) {
        std::cerr << "FAIL: empty banner active\n";
        return 1;
    }
    banner.show("ok", BannerTone::Success, 1000);
    if (!banner.isActive()) {
        std::cerr << "FAIL: shown banner inactive\n";
        return 1;
    }
    banner.clear();
    if (banner.isActive()) {
        std::cerr << "FAIL: cleared banner active\n";
        return 1;
    }

    // Verify physical refractive indices.
    auto checkIor = [](sim::MaterialId id, float expected) {
        return std::abs(sim::getMaterialOptics(id).ior - expected) < 1e-5f;
    };
    if (!sim::validateMaterialOpticsTable() || !checkIor(sim::MaterialId::Air, 1.0003f) ||
        !checkIor(sim::MaterialId::Water, 1.333f) || !checkIor(sim::MaterialId::SaltWater, 1.34f) ||
        !checkIor(sim::MaterialId::Ice, 1.31f) || !checkIor(sim::MaterialId::Oil, 1.47f) ||
        !checkIor(sim::MaterialId::Glass, 1.52f) || !checkIor(sim::MaterialId::Acid, 1.38f)) {
        std::cerr << "FAIL: MaterialOptics IOR validation\n";
        return 1;
    }

    // Verify all 8 tools and pipette sampling on continuum mixtures.
    sim::SimWorld world(64, 48, 2);
    world.clear(sim::MaterialId::Air);
    world.enableContinuum();

    world.applyToolCircle(sim::ToolMode::Material, 16, 16, 2, 0.0f, 0.0f, sim::MaterialId::Sand);
    if (world.inspect(16, 16).material != sim::MaterialId::Sand) {
        std::cerr << "FAIL: Material tool\n";
        return 1;
    }
    world.applyToolCircle(sim::ToolMode::Erase, 16, 16, 2, 0.0f, 0.0f, sim::MaterialId::Air);
    if (world.inspect(16, 16).material != sim::MaterialId::Air) {
        std::cerr << "FAIL: Erase tool\n";
        return 1;
    }
    world.applyToolCircle(sim::ToolMode::Heat, 32, 24, 3, 0.0f, 0.0f, sim::MaterialId::Air);
    const float hotTemp = world.inspect(32, 24).tempK;
    if (!std::isfinite(hotTemp) || hotTemp <= sim::kAmbientTempK) {
        std::cerr << "FAIL: Heat tool did not raise temperature\n";
        return 1;
    }
    world.applyToolCircle(sim::ToolMode::Cryo, 32, 24, 3, 0.0f, 0.0f, sim::MaterialId::Air);
    if (world.inspect(32, 24).tempK >= hotTemp) {
        std::cerr << "FAIL: Cryo tool did not lower temperature\n";
        return 1;
    }
    world.applyToolCircle(sim::ToolMode::SparkTool, 20, 20, 2, 0.0f, 0.0f, sim::MaterialId::Air);
    if (world.inspect(20, 20).charge <= 0.0f) {
        std::cerr << "FAIL: SparkTool did not inject charge\n";
        return 1;
    }
    world.applyToolLine(sim::ToolMode::Wind, 10, 10, 18, 10, 2, sim::MaterialId::Air);
    if (world.inspect(10, 10).airVx <= 0.0f) {
        std::cerr << "FAIL: Wind tool did not inject air velocity\n";
        return 1;
    }
    world.applyToolCircle(sim::ToolMode::Attractor, 40, 24, 3, 0.0f, 0.0f, sim::MaterialId::Air);
    if (world.inspect(42, 24).airVx >= 0.0f) {
        std::cerr << "FAIL: Attractor tool did not pull inward\n";
        return 1;
    }
    world.applyToolCircle(sim::ToolMode::Repulsor, 50, 24, 3, 0.0f, 0.0f, sim::MaterialId::Air);
    if (world.inspect(52, 24).airVx <= 0.0f) {
        std::cerr << "FAIL: Repulsor tool did not push outward\n";
        return 1;
    }

    // Pipette on sub-threshold fractional continuum cell (proxy == Air) and multi-species mixture.
    world.setFluidStateAt(sim::MaterialId::Water, 5, 5, 0.015f, sim::kAmbientTempK);
    if (resolveEyedropperMaterial(world, 5, 5) != sim::MaterialId::Water) {
        std::cerr << "FAIL: Eyedropper returned Air on fractional continuum Water\n";
        return 1;
    }
    world.setFluidStateAt(sim::MaterialId::Water, 6, 5, 0.25f, sim::kAmbientTempK);
    world.setFluidStateAt(sim::MaterialId::Oil, 6, 5, 0.45f, sim::kAmbientTempK);
    if (resolveEyedropperMaterial(world, 6, 5) != sim::MaterialId::Oil) {
        std::cerr << "FAIL: Eyedropper did not select dominant continuum species\n";
        return 1;
    }
    world.setCell(7, 5, sim::MaterialId::Stone);
    if (resolveEyedropperMaterial(world, 7, 5) != sim::MaterialId::Stone ||
        resolveEyedropperMaterial(world, 8, 5) != sim::MaterialId::Air) {
        std::cerr << "FAIL: Eyedropper solid/air handling\n";
        return 1;
    }

    world.loadPreset(sim::PresetId::Laboratory);
    world.step();
    for (auto v : {sim::ViewMode::Physical, sim::ViewMode::Thermal, sim::ViewMode::Pressure, sim::ViewMode::Velocity,
                   sim::ViewMode::EnergyLight}) {
        world.render(v);
        if (!world.framebuffer()) {
            std::cerr << "FAIL: null framebuffer\n";
            return 1;
        }
    }
    std::cout << "App self-tests passed.\n";
    return 0;
}

#ifdef ELEMENTA_WITH_GUI
int validateGpuPipeline() {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::cerr << SDL_GetError() << '\n';
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_Window *window = SDL_CreateWindow("GPU pipeline validation", 128, 128, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context) {
        std::cerr << SDL_GetError() << '\n';
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    int status = 0;
    const auto tempPpm = std::filesystem::temp_directory_path() / "elementa_gl_pipeline_test.ppm";
    {
        sim::app::GlShaderPipeline pipe;
        if (!pipe.initialize() || !pipe.isReady() || pipe.outputTextureId() == 0) {
            std::cerr << "FAIL: GlShaderPipeline::initialize\n";
            status = 1;
        } else {
            for (auto preset : {sim::PresetId::Laboratory, sim::PresetId::Hydrodynamics, sim::PresetId::Volcano}) {
                for (bool useContinuum : {true, false}) {
                    sim::SimWorld world(96, 64, 2);
                    world.loadPreset(preset);
                    if (useContinuum) world.enableContinuum();
                    for (int i = 0; i < 3; ++i)
                        world.step();

                    sim::app::GraphicsSettings gfx{};
                    if (!pipe.render(world, gfx, 192, 128, 0.25f, true)) {
                        std::cerr << "FAIL: GlShaderPipeline::render default (preset=" << static_cast<int>(preset)
                                  << ", continuum=" << useContinuum << ")\n";
                        status = 1;
                        break;
                    }
                    gfx.shadowsEnabled = false;
                    gfx.refractionEnabled = false;
                    gfx.bloomEnabled = false;
                    if (!pipe.render(world, gfx, 240, 160, 0.50f, false)) {
                        std::cerr << "FAIL: GlShaderPipeline::render resize/toggles (preset="
                                  << static_cast<int>(preset) << ", continuum=" << useContinuum << ")\n";
                        status = 1;
                        break;
                    }
                }
                if (status != 0) break;
            }
            GLint boundDrawFbo = -1, boundProg = -1, boundPackBuf = -1;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &boundDrawFbo);
            glGetIntegerv(GL_CURRENT_PROGRAM, &boundProg);
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &boundPackBuf);
            if (boundDrawFbo != 0 || boundProg != 0 || boundPackBuf != 0 || glGetError() != GL_NO_ERROR) {
                std::cerr << "FAIL: GL state leak after GlShaderPipeline::render\n";
                status = 1;
            }
            if (status == 0) {
                if (!pipe.saveOutputPPM(tempPpm.string())) {
                    std::cerr << "FAIL: GlShaderPipeline::saveOutputPPM\n";
                    status = 1;
                } else {
                    std::ifstream in(tempPpm, std::ios::binary);
                    std::string magic;
                    int w = 0, h = 0, maxVal = 0;
                    in >> magic >> w >> h >> maxVal;
                    in.get(); // consume single whitespace byte after maxVal
                    const auto payloadStart = in.tellg();
                    in.seekg(0, std::ios::end);
                    const auto totalSize = in.tellg();
                    const std::streamoff expectedBytes = static_cast<std::streamoff>(240) * 160 * 3;
                    if (magic != "P6" || w != 240 || h != 160 || maxVal != 255 ||
                        (totalSize - payloadStart) != expectedBytes) {
                        std::cerr << "FAIL: invalid PPM (" << magic << " " << w << "x" << h << ")\n";
                        status = 1;
                    } else {
                        in.seekg(payloadStart);
                        std::vector<uint8_t> pixels(static_cast<size_t>(expectedBytes));
                        in.read(reinterpret_cast<char *>(pixels.data()), expectedBytes);
                        const auto [minIt, maxIt] = std::minmax_element(pixels.begin(), pixels.end());
                        if (*maxIt == *minIt || *maxIt < 20) {
                            std::cerr << "FAIL: degenerate GPU PPM image output\n";
                            status = 1;
                        }
                    }
                }
            }
            pipe.shutdown();
            if (pipe.isReady() || pipe.outputTextureId() != 0) {
                std::cerr << "FAIL: GlShaderPipeline::shutdown did not clear state\n";
                status = 1;
            }
        }
    }
    std::error_code ec;
    std::filesystem::remove(tempPpm, ec);
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    if (status == 0) std::cout << "GPU shader pipeline validation passed.\n";
    return status;
}
#endif

} // namespace

int main(int argc, char **argv) {
    constexpr int kMinGridDim = 32;
    constexpr int kMaxGridDim = 4096;
    constexpr int kMaxCliTicks = 10000000;

    int width = 480;
    int height = 270;
    unsigned threads = 0;
    sim::PresetId preset = sim::PresetId::Laboratory;
    sim::ViewMode view = sim::ViewMode::Physical;
    int benchmarkTicks = 0;
    int dumpTicks = -1;
    bool continuum = true;
    bool gpuDump = false;
    bool gpuMomentumTest = false;
    bool gpuWorldTest = false;
    bool appSelfTest = false;
    bool gpuPipelineTest = false;
    bool gpuFluid = false, cpuFluid = false;
    std::string dumpPath;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage();
            return 0;
        } else if (arg == "--test-app") {
            appSelfTest = true;
        } else if (arg == "--test-gpu-pipeline") {
            gpuPipelineTest = true;
        } else if (arg == "--test-gpu-momentum") {
            gpuMomentumTest = true;
        } else if (arg == "--test-gpu-world") {
            gpuWorldTest = true;
        } else if (arg == "--gpu-fluid") {
            gpuFluid = true;
        } else if (arg == "--cpu-fluid") {
            cpuFluid = true;
        } else if (arg == "--continuum") {
            continuum = true;
        } else if (arg == "--legacy-particles") {
            continuum = false;
        } else if (arg == "--width") {
            int val = 0;
            if (i + 1 >= argc || !parseIntStrict(argv[++i], val) || val <= 0 || val > kMaxGridDim) {
                std::cerr << "Valore non valido o mancante per --width (atteso intero positivo <= " << kMaxGridDim
                          << ").\n";
                return 1;
            }
            width = std::max(kMinGridDim, val);
        } else if (arg == "--height") {
            int val = 0;
            if (i + 1 >= argc || !parseIntStrict(argv[++i], val) || val <= 0 || val > kMaxGridDim) {
                std::cerr << "Valore non valido o mancante per --height (atteso intero positivo <= " << kMaxGridDim
                          << ").\n";
                return 1;
            }
            height = std::max(kMinGridDim, val);
        } else if (arg == "--threads") {
            int val = 0;
            if (i + 1 >= argc || !parseIntStrict(argv[++i], val) || val < 0 || val > 1024) {
                std::cerr << "Valore non valido o mancante per --threads (atteso intero >= 0).\n";
                return 1;
            }
            threads = static_cast<unsigned>(val);
        } else if (arg == "--preset") {
            if (i + 1 >= argc || !parsePreset(argv[i + 1], preset)) {
                std::cerr << "Preset non valido o mancante per --preset.\n";
                return 1;
            }
            ++i;
        } else if (arg == "--view") {
            if (i + 1 >= argc || !parseView(argv[i + 1], view)) {
                std::cerr << "Modalita' non valida o mancante per --view.\n";
                return 1;
            }
            ++i;
        } else if (arg == "--benchmark") {
            if (i + 1 < argc) {
                const std::string_view next = argv[i + 1];
                if (next != "-h" && next.rfind("--", 0) != 0) {
                    int val = 0;
                    if (!parseIntStrict(argv[++i], val) || val < 1 || val > kMaxCliTicks) {
                        std::cerr << "Valore non valido per --benchmark (atteso intero >= 1).\n";
                        return 1;
                    }
                    benchmarkTicks = val;
                    continue;
                }
            }
            benchmarkTicks = 100;
        } else if (arg == "--dump-ppm" || arg == "--dump-gpu-ppm") {
            gpuDump = arg == "--dump-gpu-ppm";
            int val = 0;
            if (i + 2 >= argc || !parseIntStrict(argv[++i], val) || val < 0 || val > kMaxCliTicks) {
                std::cerr << "Argomenti non validi o mancanti per --dump-ppm <ticks> <file>.\n";
                return 1;
            }
            const std::string_view pathArg = argv[++i];
            if (pathArg.empty() || pathArg.rfind("--", 0) == 0) {
                std::cerr << "Percorso file mancante o non valido per --dump-ppm <ticks> <file>.\n";
                return 1;
            }
            dumpTicks = val;
            dumpPath = std::string(pathArg);
        } else {
            std::cerr << "Opzione sconosciuta: " << arg << "\n";
            printUsage();
            return 1;
        }
    }

    const int testModeCount = static_cast<int>(gpuMomentumTest) + static_cast<int>(gpuWorldTest) +
                              static_cast<int>(appSelfTest) + static_cast<int>(gpuPipelineTest);
    if ((gpuFluid && cpuFluid) || (gpuFluid && !continuum) ||
        (testModeCount > 0 && (benchmarkTicks > 0 || dumpTicks >= 0)) || testModeCount > 1) {
        std::cerr << "Opzioni GPU/CPU o modalita' di verifica incompatibili.\n";
        return 1;
    }
    if (benchmarkTicks > 0 && dumpTicks >= 0) {
        std::cerr << "--benchmark e --dump-ppm sono modalita' alternative.\n";
        return 1;
    }

    if (appSelfTest) {
        return runAppSelfTest();
    }
    if (gpuPipelineTest) {
#ifdef ELEMENTA_WITH_GUI
        return validateGpuPipeline();
#else
        std::cerr << "La verifica GPU pipeline richiede una build con OpenGL.\n";
        return 1;
#endif
    }
    if (gpuMomentumTest || gpuWorldTest) {
#ifdef ELEMENTA_WITH_GUI
        return sim::app::validateGpuMomentum(gpuWorldTest);
#else
        std::cerr << "La verifica GPU richiede una build con OpenGL.\n";
        return 1;
#endif
    }
    sim::SimWorld world(width, height, threads);
    world.loadPreset(preset);
    if (continuum) world.enableContinuum();

    if (benchmarkTicks > 0) {
        const unsigned activeThreads = sim::ThreadPool(threads).totalThreads();
        const unsigned hwThreads = std::thread::hardware_concurrency();
#ifdef ELEMENTA_WITH_GUI
        std::unique_ptr<sim::app::SdlApp> gpuSession;
        if (gpuFluid) {
            gpuSession = std::make_unique<sim::app::SdlApp>(world, view, preset, threads);
            if (!gpuSession->create(640, 480, true, true)) return 1;
            if (!gpuSession->gpuMomentumActive()) {
                std::cerr << "Benchmark GPU non disponibile: backend non attivo.\n";
                return 1;
            }
        }
#else
        if (gpuFluid) {
            std::cerr << "Il benchmark GPU richiede una build OpenGL.\n";
            return 1;
        }
#endif
        const auto t0 = std::chrono::steady_clock::now();
        double sumFluid = 0.0, sumThermo = 0.0, sumReact = 0.0, sumPart = 0.0, sumLight = 0.0;
        double sumMomentum = 0.0, sumPressure = 0.0, sumTransport = 0.0, sumView = 0.0;
        for (int t = 0; t < benchmarkTicks; ++t) {
            world.step();
            world.render(view);
            const auto &st = world.stats();
            sumFluid += st.fluidMs;
            sumThermo += st.thermoMs;
            sumReact += st.reactionMs;
            sumPart += st.particleMs;
            sumLight += st.lightMs;
            sumMomentum += st.continuumMomentumMs;
            sumPressure += st.continuumPressureMs;
            sumTransport += st.continuumTransportMs;
            sumView += st.continuumViewMs;
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double totalMs = std::max(1e-6, std::chrono::duration<double, std::milli>(t1 - t0).count());
        const double avgMs = totalMs / static_cast<double>(benchmarkTicks);
        const double mpixPerSec = (static_cast<double>(world.pixelCount()) * benchmarkTicks) / (totalMs * 1000.0);
#ifdef ELEMENTA_WITH_GUI
        if (gpuSession && !gpuSession->gpuMomentumActive()) {
            std::cerr << "Benchmark invalidato: il backend GPU e' passato al fallback CPU.\n";
            return 1;
        }
#endif

        std::cout << "Benchmark completato:\n"
                  << "  Griglia:     " << width << "x" << height << " (" << world.pixelCount()
                  << " pixel simulati/tick)\n"
                  << "  Thread:      " << activeThreads
                  << (threads == 0 ? " (auto, hw=" + std::to_string(hwThreads) + ")"
                                   : " (richiesti=" + std::to_string(threads) + ")")
                  << "\n"
                  << "  Tick:        " << benchmarkTicks << "\n"
                  << "  Tempo tot:   " << totalMs << " ms\n"
                  << "  Media/tick:  " << avgMs << " ms (" << (1000.0 / avgMs) << " tick/s, rendering CPU)\n"
                  << "  Throughput:  " << mpixPerSec << " MPixel/s\n"
                  << "  Breakdown medio: Fluido=" << (sumFluid / benchmarkTicks)
                  << "ms | TermoElettr=" << (sumThermo / benchmarkTicks)
                  << "ms | Reazioni=" << (sumReact / benchmarkTicks) << "ms | Particelle=" << (sumPart / benchmarkTicks)
                  << "ms | Luce=" << (sumLight / benchmarkTicks) << "ms\n";
        if (continuum)
            std::cout << "  Continuum: Momento=" << sumMomentum / benchmarkTicks
                      << "ms | Pressione=" << sumPressure / benchmarkTicks
                      << "ms | Trasporto=" << sumTransport / benchmarkTicks << "ms | Vista=" << sumView / benchmarkTicks
                      << "ms\n";
        return 0;
    }

    if (dumpTicks >= 0) {
        if (gpuDump) {
#ifdef ELEMENTA_WITH_GUI
            if (view != sim::ViewMode::Physical) {
                std::cerr << "Nota: --dump-gpu-ppm esporta sempre la vista fisica (--view ignorato).\n";
            }
            sim::app::SdlApp capture(world, sim::ViewMode::Physical, preset, threads);
            if (!capture.create(1280, 780, !cpuFluid, true)) return 1;
            for (int t = 0; t < dumpTicks; ++t)
                world.step();
            if (!capture.saveGpuPPM(dumpPath)) {
                std::cerr << "Errore nell'esportazione GPU PPM in " << dumpPath << "\n";
                return 1;
            }
            std::cout << "Salvato snapshot GPU PPM al tick " << dumpTicks << " in " << dumpPath << "\n";
            return 0;
#else
            std::cerr << "Esportazione GPU non disponibile nella build headless.\n";
            return 1;
#endif
        }
        if (gpuFluid) {
            std::cerr << "Per il moto GPU usa --dump-gpu-ppm.\n";
            return 1;
        }
        for (int t = 0; t < dumpTicks; ++t) {
            world.step();
        }
        if (!world.savePPM(dumpPath, view)) {
            std::cerr << "Errore nel salvataggio di " << dumpPath << "\n";
            return 1;
        }
        std::cout << "Salvato snapshot PPM (" << width << "x" << height << ") al tick " << dumpTicks << " in "
                  << dumpPath << "\n";
        return 0;
    }

#ifdef ELEMENTA_WITH_GUI
    sim::app::SdlApp app(world, view, preset, threads);
    if (!app.create(1280, 780, !cpuFluid)) {
        std::cerr << "Impossibile inizializzare la finestra SDL3/OpenGL.\n";
        return 1;
    }
    return app.run();
#else
    std::cerr << "Modalita' GUI disabilitata in questa build (ELEMENTA_BUILD_GUI=OFF); usa --benchmark o --dump-ppm.\n";
    printUsage();
    return 1;
#endif
}
