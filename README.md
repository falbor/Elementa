# Elementa — Simulatore Fisico 2D Multifase ad Alte Prestazioni (C++20)

[![CI - Build & Test](https://github.com/falbor/Elementa/actions/workflows/ci.yml/badge.svg)](https://github.com/falbor/Elementa/actions/workflows/ci.yml)
[![Code Quality & Static Analysis](https://github.com/falbor/Elementa/actions/workflows/code-quality.yml/badge.svg)](https://github.com/falbor/Elementa/actions/workflows/code-quality.yml)
[![Nightly Build & Pre-Release](https://github.com/falbor/Elementa/actions/workflows/nightly.yml/badge.svg)](https://github.com/falbor/Elementa/actions/workflows/nightly.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![SDL3 + OpenGL 3.3](https://img.shields.io/badge/GUI-SDL3%20%2B%20OpenGL%203.3%20Core-5586A4)

**Elementa** è un motore di simulazione fisica 2D multifase in **C++20** progettato per eseguire ad ogni passo di integrazione il calcolo accoppiato di fluidodinamica continua, aerodinamica euleriana, termodinamica, elettrodinamica, cinetica chimica, dinamica particellare e trasporto radiativo su ciascuna cella della griglia (`480×270` di default = `129.600` pixel, configurabile da `32` a `4096` pixel per asse).

Il nucleo fisico (`sim_core`) è completamente indipendente da librerie grafiche esterne, mentre l'applicazione interattiva (`pixel_sim`) combina **SDL3 + Dear ImGui + OpenGL 3.3 Core** con accelerazione GPU opzionale per l'avvezione e la viscosità dei fluidi (`GlMomentum`) e una pipeline ottica multi-pass per il rendering fisico in tempo reale.

---

## 1. Architettura Fisica e Numerica

Ogni tick simula l'interazione accoppiata fra campi continui (liquidi e gas) e fase discreta (solidi, polveri ed energia) attraverso cinque moduli principali:

1. **Fluidodinamica Continua Multifase (`ContinuumWorld`, `ContinuumInterface`, `ContinuumMomentum`, `ContinuumPressure`, `ContinuumTransport`)**
   - I liquidi (inclusi lava, metallo fuso e vetro fuso) e i gas sono rappresentati tramite **campi continui di frazione di volume, calore ed età** trasportati in modo conservativo, consentendo la coesistenza di più specie nella medesima cella.
   - **Ricostruzione VOF/PLIC (`ContinuumInterface`)**: stima delle normali su stencil `3×3`, ricostruzione lineare dell'interfaccia a volume finito, limitatore di capacità sulle celle riceventi tramite instradamento dei residui e applicazione della pressione atmosferica sulla superficie libera effettiva.
   - **Proiezione MAC a densità variabile (`ContinuumMomentum`, `ContinuumPressure`)**: velocità definite sulle facce di griglia, viscosità, galleggiamento/separazione per densità lungo la gravità, proiezione di pressione con regioni liquide disconnesse compattate in memoria contigua.
   - È disponibile il flag `--legacy-particles` per confrontare il modello continuo predefinito (`--continuum`) con il modello particellare discreto originale.

2. **Aerodinamica Euleriana & Boussinesq (`FluidSolver`)**
   - Campo di velocità dell'aria `(airVx, airVy)` e campo di pressione scalare `P` su griglia euleriana.
   - Spinta di galleggiamento termico in approssimazione di Boussinesq, peso idrostatico, avvezione semi-Lagrangiana, vorticity confinement, divergenza solid-aware e risolutore di Poisson **Red-Black Gauss-Seidel** con condizioni al contorno di Neumann sui solidi.

3. **Termodinamica di Fourier & Elettrodinamica (`ThermoElectric`)**
   - Conduzione termica simmetrica di Fourier con conservazione dell'energia termica totale $\sum c_i T_i$ e raffreddamento radiativo.
   - Conduzione elettrica implicita tramite **Red-Black SOR** attraverso metalli, batterie, acqua salata, acidi e plasma, con generazione termica per effetto Joule ($I^2 R$) e scariche/archi elettrici dielettrici.

4. **Chimica, Transizioni di Fase & Cinematica Particellare (`Reactions`, `ParticlePhysics`)**
   - **Transizioni di fase**: fusione/solidificazione (`Ghiaccio ↔ Acqua`, `Sabbia → Vetro Fuso ↔ Vetro`, `Pietra ↔ Lava ↔ Ossidiana`, `Metallo ↔ Metallo Fuso`) ed ebollizione/condensazione (`Acqua ↔ Vapore`, `Acqua Salata → Vapore + Sale`).
   - **Reazioni chimiche ed energetiche**: combustione ed esplosioni (`Polvere da Sparo`, `Nitroglicerina`, `Metano`, `Olio`, `Legno`, `Pianta`), corrosione esotermica da `Acido`, dissoluzione del `Sale` e idratazione vegetale; anche i componenti minoritari nelle miscele continue partecipano alle reazioni.
   - **Cinematica particellare DDA**: integrazione sub-pixel `(fx, fy)`, raycast DDA multi-step anti-tunneling, gradiente di pressione (`-∇P / ρ`), resistenza aerodinamica, angolo di riposo per polveri granulari, trasferimento di quantità di moto negli urti e quattro regimi gravitazionali (`Terra`, `Zero-G`, `Inversa`, `Radiale al Centro`).

5. **Ottica Fisica & Pipeline Shader OpenGL 3.3 Core (`MaterialOptics`, `Renderer`, `GlShaderPipeline`)**
   - Proprietà ottiche condivise CPU/GPU in `include/sim/MaterialOptics.hpp` (indice di rifrazione, assorbimento spettrale Beer-Lambert, trasmittanza, normali 2.5D e texture procedurali per tutti i 28 materiali).
   - **Pipeline OpenGL 3.3 Core (`1 Fisico`)**: ombre 2D direzionali e locali, rifrazione secondo la legge di Snell con riflessione interna totale (TIR), riflettanza di Schlick Fresnel, assorbimento spettrale Beer-Lambert, emissione di corpo nero Planck/Wien HDR (`blackbodyHDR`), caustiche, distorsione termica (*heat-haze*), bloom HDR e tone mapping **ACES Filmic**, con interpolazione premoltiplicata di colore e copertura delle miscele fluide e fallback automatico su `Renderer` CPU.

---

## 2. Catalogo Materiali, Strumenti e Preset

- **28 Materiali**: `Aria`, `Sabbia`, `Acqua`, `Acqua Salata`, `Sale`, `Pietra`, `Legno`, `Metallo`, `Metallo Fuso`, `Vetro`, `Vetro Fuso`, `Ghiaccio`, `Neve`, `Pianta`, `Olio`, `Acido`, `Lava`, `Ossidiana`, `Polvere da Sparo`, `Nitroglicerina`, `Fuoco`, `Fumo`, `Vapore`, `Metano`, `Scintilla`, `Plasma`, `Batteria (4V)`, `Muro Indistruttibile`.
- **8 Strumenti Fisici**: `Pittura`, `Vento`, `Calore`, `Freddo`, `Scintilla`, `Attrattore`, `Repulsore`, `Gomma`.
- **6 Preset Preconfigurati**:
  - `lab` — Laboratorio multi-materiale e termodinamica
  - `volcano` — Camera magmatica, lava, roccia e convezione termica
  - `hydro` — Vasca idrodinamica multifase (acqua, olio, acidi e ostacoli)
  - `explosives` — Innesco di polvere da sparo, nitroglicerina e metano
  - `electric` — Circuito con batterie 4V, conduttori metallici, acqua salata e archi
  - `zerog` — Orbita in microgravità con dinamica radiale/inerziale

---

## 3. Controlli Interattivi GUI & Viste Diagnostiche SI

### Controlli Interattivi (SDL3 + Dear ImGui + OpenGL 3.3)
| Input | Azione |
|---|---|
| **Click sinistro / trascinamento** | Applica il materiale o lo strumento selezionato |
| **Click destro / trascinamento** | Cancella ad `Aria` (`Gomma`) |
| **`Shift + Drag` (sinistro / destro)** | Traccia una linea retta con anteprima geometrica (`Esc` annulla) |
| **Click centrale o `Alt + Click` sinistro** | Pipetta (campiona il materiale o la specie fluida dominante della miscela) |
| **Rotella mouse o `[` / `]`** | Regola il raggio del pennello (`0..35 px`) |
| **`Spazio`** / **`N`** | Pausa / Riprendi simulazione · Avanza di `+1` tick in pausa |
| **`C`** / **`R`** | Pulisci griglia · Ripristina preset corrente |
| **`S`** | Esporta snapshot PPM (`snapshot_tick_<tick>.ppm`) |
| **`1..5`** | Cambia vista diagnostica |
| **`F6`** | Attiva/disattiva la pipeline shader OpenGL 3.3 Core in vista `1 Fisico` |
| **`G`** / **`B`** / **`Esc`** | Cicla modalità gravità (`Terra`, `Zero-G`, `Inversa`, `Centro`) · Bordi chiusi/aperti · Annulla linea / Esci |

Nella barra laterale `SHADER & LUCE (F6)` sono inoltre configurabili i toggle `Shader GL3`, `Ombre 2D`, `Rifrazione`, `Bloom HDR` e gli slider `Luce Amb.` (`0.05..1.00`), `Sole` (`0.00..1.50`) e `Bloom` (`0.00..1.50`).

### Viste Diagnostiche & Telemetria SI
1. **`1 Fisico`** — Rendering ottico fotorealistico (shader GL3 multi-pass o renderer CPU).
2. **`2 Termico`** — Mappa termica *Inferno* calibrata in Kelvin / °C.
3. **`3 Pressione`** — Campo di pressione fluido/idrodinamico.
4. **`4 Velocità`** — Modulo e vettori del campo di moto.
5. **`5 Luce/Carica`** — Trasporto radiativo RGB, emissività e potenziale elettrico (`V`).

La sonda pixel in tempo reale mostra temperatura (`K` / `°C`), densità (`kg/m³`), velocità (`px/tick`), potenziale elettrico (`V`), composizione frazionaria delle specie continue nella cella, thread attivi, stato dell'accelerazione GPU e residuo di convergenza della pressione.

---

## 4. Compilazione Multipiattaforma

Prerequisiti: **CMake** (`>= 3.21`; `>= 3.24` su macOS), **Ninja** e un compilatore **C++20** (Clang/LLVM-MinGW, GCC, MSVC o AppleClang). Con `ELEMENTA_BUILD_GUI=ON`, CMake scarica e compila staticamente tramite `FetchContent` **SDL3** (`release-3.4.20`) e **Dear ImGui** (`v1.93.0-docking`), collegandosi al driver OpenGL di sistema.

### Preset CMake Disponibili (`CMakePresets.json`)

| Piattaforma | Preset | Compilatore / Profilo | Note |
|---|---|---|---|
| **Windows** | `win-clang-release` / `win-clang-debug` | Clang / LLVM-MinGW | Build statica MinGW (`-static` su eseguibili) |
| **Windows** | `win-msvc-release` / `win-msvc-debug` | MSVC `cl` | `/W4 /O2` |
| **Linux** | `linux-gcc-release` / `linux-clang-release` | GCC `g++` / Clang `clang++` | Release ottimizzata con IPO/LTO |
| **Linux** | `linux-asan-ubsan` | Clang `RelWithDebInfo` | AddressSanitizer + UndefinedBehaviorSanitizer |
| **macOS** | `macos-clang-release` | AppleClang | Apple Silicon (`arm64`) e Intel |

```powershell
# Esempio: configurazione e compilazione su Windows (Clang/LLVM-MinGW Release)
cmake --preset win-clang-release
cmake --build --preset win-clang-release
```

### Dipendenze Linux (Ubuntu/Debian)

```bash
sudo apt-get install -y ninja-build pkg-config \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev \
  libxkbcommon-dev libgl1-mesa-dev libegl1-mesa-dev libwayland-dev libdecor-0-dev libdbus-1-dev
```

### Build Solo CLI Headless (senza SDL3, Dear ImGui e OpenGL)

```bash
cmake -B build-cli -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release -DELEMENTA_BUILD_GUI=OFF
cmake --build build-cli
```

### Opzioni CMake Principali

| Opzione | Default | Descrizione |
|---|---|---|
| `ELEMENTA_BUILD_GUI` | `ON` | Compila l'interfaccia SDL3 + Dear ImGui + OpenGL 3.3 in `pixel_sim` |
| `ELEMENTA_BUILD_TESTS` | `ON` | Compila `pixel_sim_tests` e `continuum_tests` |
| `ELEMENTA_ENABLE_IPO` | `ON` | Abilita Link-Time / Interprocedural Optimization in Release |
| `ELEMENTA_NATIVE_CPU` | `OFF` | Ottimizza per la CPU locale (`-march=native` o `/arch:AVX2` su MSVC x86/x64) |
| `ELEMENTA_ENABLE_SANITIZERS` | `OFF` | Abilita ASan + UBSan su Clang/GCC |
| `ELEMENTA_WARNINGS_AS_ERRORS` | `OFF` | Tratta tutti i warning del compilatore come errori (`-Werror` / `/WX`) |

---

## 5. CLI, Suite di Verifica Scientifica & Test

### Suite CTest & Audit Numerici

```powershell
# Esecuzione completa (12/12 test in Release, 11/11 in Debug/Sanitizers escludendo 'extended')
ctest --preset win-clang-release
```

La suite verifica:
- **`PixelPhysicsUnitTests`** (`pixel_sim_tests`): 38 test unitari su termodinamica, galleggiamento di Boussinesq, contenimento dietro pareti spesse 1 pixel, stratificazione dei liquidi, chimica/reazioni, elettrodinamica e determinismo multithread (`1` vs `20` thread).
- **`ContinuumTransportTests`** (`continuum_tests`): conservazione di massa/calore/età, coesistenza in miscela, limite di riempimento cella, pennacchi termici, viscosità, superficie libera e compattezza della caduta liquida.
- **`ContinuumSurfaceAccuracy`** (`--accuracy-audit`): verifica della ricostruzione dell'interfaccia PLIC e delle normali `3×3`.
- **`ContinuumRotationAccuracy`** (`--rotation-audit`): confronto di forma e conservazione su un disco liquido dopo rotazione completa a due risoluzioni.
- **`ContinuumNormalResolution`** (`--normal-resolution`): prova estesa su tutti e 6 i preset a `480×270` per 60 tick.
- **`AppSelfTests`** (`pixel_sim --test-app`) e test CLI (`CliDefaultContinuum`, `CliLegacyFallback`, `ContinuumCliSmoke`, validazione argomenti).

Per la verifica prolungata di stabilità su tutti i 6 preset (600 tick a `480×270`):

```powershell
.\build\win-clang-release\continuum_tests.exe --long-run
```

### Esecuzione GUI & Opzioni CLI (`pixel_sim`)

```powershell
# Avvio GUI interattiva
.\build\win-clang-release\pixel_sim.exe

# Benchmark headless CPU (e GPU con --gpu-fluid in sessione OpenGL)
.\build\win-clang-release\pixel_sim.exe --benchmark 150 --threads 0
.\build\win-clang-release\pixel_sim.exe --preset hydro --benchmark 100 --gpu-fluid

# Esportazione snapshot PPM (renderer CPU e pipeline OpenGL 3.3 GPU)
.\build\win-clang-release\pixel_sim.exe --width 640 --height 360 --preset volcano --view thermal --dump-ppm 100 snapshot.ppm
.\build\win-clang-release\pixel_sim.exe --preset hydro --dump-gpu-ppm 60 hydro-gpu.ppm

# Diagnostica app e validazioni numeriche GPU OpenGL 3.3
.\build\win-clang-release\pixel_sim.exe --test-app
.\build\win-clang-release\pixel_sim.exe --test-gpu-momentum
.\build\win-clang-release\pixel_sim.exe --test-gpu-world
.\build\win-clang-release\pixel_sim.exe --test-gpu-pipeline
```

Flag principali: `--width <N>`, `--height <N>`, `--preset <lab|volcano|hydro|explosives|electric|zerog>`, `--view <physical|thermal|pressure|velocity|light>`, `--threads <N>` (`0` = auto), `--continuum` (predefinito), `--legacy-particles`, `--gpu-fluid`, `--cpu-fluid`, `--help`.

---

## 6. Prestazioni & Parallelismo Ibrido CPU/GPU

- **ThreadPool lock-free ad alte prestazioni (`include/sim/ThreadPool.hpp`)**: scalabilità fino a **64 thread**, wrapper task senza allocazioni dinamiche, allineamento su cache-line da 64 byte, chunking dinamico `4×` con work-stealing, barriera ibrida spin-then-sleep con ordinamento `seq_cst` portabile su x86-64 e ARM64 e disabilitazione automatica dello spin in caso di oversubscription.
- **Zero allocazioni per tick & Cache Visuale $O(1)$**: buffer persistenti contigui su tutta la pipeline continua, bitmask delle specie attive a 28 bit e cache RGBA premoltiplicata calcolata in parallelo.
- **Accelerazione GPU (`GlMomentum`)**: nella GUI (e con `--gpu-fluid`), avvezione e viscosità dei fluidi continui vengono eseguite su GPU tramite OpenGL 3.3 dopo auto-verifica numerica sul driver; pressione e trasporto conservativo restano su CPU con fallback automatico (`--cpu-fluid` per forzare la CPU).

### Sintesi Benchmark (`480×270`, 60 tick, 20 thread)

Riferimento su **Intel Core i9-10900K** (20 thread) + **NVIDIA GeForce RTX 4070 Ti**, build `win-clang-release` con `ELEMENTA_NATIVE_CPU=ON`:

| Preset (`480×270`) | Tempo medio/tick (CPU) | Throughput | Note |
|---|---:|---:|---|
| **Idrodinamica (`hydro`)** | `30,17 ms/tick` | `33,14 tick/s` | Accelerazione `2,20×` (`5,52×` vs baseline iniziale) |
| **Laboratorio (`lab`)** | `36,55 ms/tick` | `27,36 tick/s` | Accelerazione `2,08×` (`4,41×` vs baseline iniziale) |
| **Orbita Zero-G (`zerog`)** | `36,03 ms/tick` | `27,75 tick/s` | Accelerazione `2,14×` (`4,11×` vs baseline iniziale) |
| **Legacy (`--legacy-particles`)** | `9,05–9,06 ms/tick` | `110,3–110,5 tick/s` | Modello discreto su `lab` / `volcano` |

Sul microbenchmark `--test-gpu-momentum` (`480×270`, RTX 4070 Ti), il calcolo GPU registra un errore massimo di `1,39028e-05` rispetto al riferimento CPU (`1,5679 ms` vs `1,9049 ms`, inclusi upload e readback sincronizzati).

Documentazione tecnica di approfondimento:
- [CONTINUUM_PLAN.md](CONTINUUM_PLAN.md) — Specifica del modello continuo multifase, trasporto PLIC e limiti noti.
- [PERFORMANCE_REPORT.md](PERFORMANCE_REPORT.md) — Metodologia, dati completi di benchmark e verifiche Sanitizer/TSan.
- [DEBUG_AUDIT_REPORT.md](DEBUG_AUDIT_REPORT.md) — Audit numerico di precisione, rotazione e stabilità del risolutore.

---

## 7. Struttura dei Branch & Pipeline CI/CD

Il repository mantiene tre branch canonici:
- **`main`**: branch principale di sviluppo, verificato automaticamente su Windows (MSVC Release/Debug e MSYS2 UCRT64 Clang/GCC), Ubuntu (GCC/Clang + ASan/UBSan) e macOS Apple Silicon (`macos-latest`), oltre ad analisi statica (`cppcheck`, `-Werror`, validazione `CMakePresets.json`, `clang-format`).
- **`nightly`**: branch di integrazione continua allineato automaticamente a `main` al superamento di CI e Code Quality (`sync-nightly.yml`), con compilazione dei pacchetti multipiattaforma e pubblicazione della pre-release rolling `nightly-latest`.
- **`stable`**: branch di rilascio per build di produzione firmate da checksum SHA-256 e release GitHub ufficiali (`v*.*.*` / `stable-latest`).
