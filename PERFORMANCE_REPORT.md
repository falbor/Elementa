# Ottimizzazione del simulatore — 5 dicembre 2026

Misure su **Intel Core i9-10900K** (10 core / 20 thread hardware attivi, Clang 23.1.1 `win-clang-release` con `ELEMENTA_NATIVE_CPU=ON` e `ELEMENTA_WARNINGS_AS_ERRORS=ON`) + **NVIDIA GeForce RTX 4070 Ti** (driver OpenGL 3.3.0 NVIDIA 621.47), griglia **480×270** (129.600 pixel). Ogni prova CPU esegue simulazione e rendering CPU headless; le prove `-GpuFluid` accelerano l'avvezione e viscosità dei fluidi continui su GPU via contesto OpenGL nascosto (pressione e trasporto restano su CPU); il valore in tick/s non rappresenta gli FPS della GUI OpenGL.

## Aggiornamento del 5 dicembre 2026: parallelismo a 20 thread, cache visuale O(1), bitmask specie attive e zero allocazioni per tick

Principali ottimizzazioni integrate su `nightly`:
- **ThreadPool fino a 64 thread (20 attivi su i9-10900K)**: rimosso il limite precedente a 8 thread (`ThreadPool.hpp`), sostituito `std::function` con wrapper senza allocazioni, allineamento cache-line 64B, barriera ibrida spin-then-sleep e chunking dinamico 4x (con soglia `count >= 16` per le isole di pressione).
- **Zero allocazioni per tick e strutture dati contigue**: eliminati buffer temporanei in `SimWorld.cpp`, `ThermoElectric.cpp` (`m_rowFlags`, LUT statica `getLightTransDiagLUT()` al posto di `5*W*H` `std::sqrt`), `ContinuumWorld.cpp`, `ContinuumPressure.cpp` (buffer persistenti + `CompactRow` contiguo `0..S-1` e `cgChunks=32` paralleli), `ContinuumTransport.cpp` (buffer circolare `pending` persistente, fast-path zero-excess) e `Renderer.cpp` (`thread_local` framebuffer).
- **Bitmask specie attive (`m_activeMask` 28-bit) e `fluidVisualAt` O(1)**: `ContinuumTransport` mantiene maschere delle specie presenti ed età attive e calcola in parallelo la cache RGBA premoltiplicata Beer-Lambert `m_visual` (aggiornata in parallelo a fine `stepContinuum()` e puntualmente su `setState`/`clearCell`/`swapCells`/`convertAmount`/`age`), rendendo O(1) il lookup di `Renderer.cpp` e dell'upload GPU.
- **Parallelizzazione e percorsi rapidi**: parallelizzati `ContinuumInterface::reconstructSurface` (gather 3×3 race-free), `ContinuumMomentum`, `ContinuumPressure` setup/divergence/velocity-update, `ContinuumTransport` (`synchronizeTemperature`, `age`, `separateLiquids` checkerboard 4-passi, `diffuseGases` gather 4-vicini, `advect`, `advectLiquids`), `ContinuumWorld`, `computeStats`, `computeTotalThermalEnergy`, `ThermoElectric` e `Reactions` (bitmask per-riga `m_rowSpeciesMask` e skip rapido `Air`).

Mediane di tre esecuzioni alternate (`scripts/benchmark-performance.ps1`, 60 tick a 480×270, 20 thread):

### Confronto CPU vs baseline pre-swarm (`build/pixel_sim.exe.before-swarm.bak`)

| Preset | Prima (ms/tick) | Dopo (ms/tick) | Accelerazione |
|---|---:|---:|---:|
| Idrodinamica (`hydro`) | 66,1359 | 30,1237 | **2,20×** |
| Laboratorio (`lab`) | 74,4156 | 35,8537 | **2,08×** |
| Zero-G (`zerog`) | 77,1548 | 36,0296 | **2,14×** |

### Confronto `-GpuFluid` vs baseline pre-swarm (`build/pixel_sim.exe.before-swarm.bak -GpuFluid`)

| Preset | Prima `-GpuFluid` (ms/tick) | Dopo `-GpuFluid` (ms/tick) | Accelerazione |
|---|---:|---:|---:|
| Idrodinamica (`hydro`) | 63,5054 | 30,2271 | **2,10×** |
| Laboratorio (`lab`) | 72,4237 | 36,9773 | **1,96×** |
| Zero-G (`zerog`) | 73,0042 | 34,6155 | **2,11×** |

### Confronto CPU vs baseline pre-ottimizzazione (`build/pixel_sim.exe.before-performance.bak`)

| Preset | Pre-perf (ms/tick) | Attuale (ms/tick) | Accelerazione |
|---|---:|---:|---:|
| Idrodinamica (`hydro`) | 164,96 | 29,8904 | **5,52×** |
| Laboratorio (`lab`) | 161,891 | 36,7159 | **4,41×** |
| Zero-G (`zerog`) | 146,932 | 35,7877 | **4,11×** |

Dettaglio medio per stadio (CPU, 60 tick a 480×270, 20 thread):
- `hydro`: **30,17 ms/tick** (`33,14 tick/s`) — Fluido `25,46 ms` (Momento `2,08 ms`, Pressione `10,13 ms`, Trasporto `11,30 ms`, Vista `0,26 ms`) | TermoElettr `0,40 ms` | Reazioni `1,16 ms` | Particelle `0,36 ms` | Luce `0,90 ms`
- `lab`: **36,55 ms/tick** (`27,36 tick/s`) — Fluido `28,41 ms` (Momento `2,74 ms`, Pressione `11,93 ms`, Trasporto `11,46 ms`, Vista `0,58 ms`) | TermoElettr `1,68 ms` | Reazioni `1,85 ms` | Particelle `1,78 ms` | Luce `0,91 ms`
- `zerog`: **36,03 ms/tick** (`27,75 tick/s`) — Fluido `27,87 ms` (Momento `2,08 ms`, Pressione `12,61 ms`, Trasporto `10,96 ms`, Vista `0,35 ms`) | TermoElettr `1,67 ms` | Reazioni `1,46 ms` | Particelle `2,26 ms` | Luce `0,90 ms`
- Legacy (`--legacy-particles`): `volcano` **9,06 ms/tick** (`110,33 tick/s`), `lab` **9,05 ms/tick** (`110,48 tick/s`).
- Microbenchmark `--test-gpu-momentum` (RTX 4070 Ti): 64×48 max error `5,84126e-06` (CPU `0,1569 ms`, GPU `0,2455 ms`); 480×270 max error `1,39028e-05` (CPU `1,9049 ms`, GPU `1,5679 ms`, inclusi upload/readback sincronizzati).

Dati JSON completi: `build/perf-cpu-vs-swarm.json`, `build/perf-gpu-vs-swarm.json`, `build/perf-cpu-vs-preperf.json`. `build/pixel_sim.exe` è sincronizzato con `build/win-clang-release/pixel_sim.exe` (SHA256 `5F192828CFE0EB5813CD130999EF975BC63BC175D2BC3DC7A270498FB03A2ACD`).

Verifica Linux in container Docker (`ubuntu:24.04`, sorgenti montati `/src:ro`, 20 thread, `-DELEMENTA_WARNINGS_AS_ERRORS=ON`):
- `linux-gcc-release` (GCC 13.3.0): **12/12 CTest superati** in **49,07 s** (`ContinuumNormalResolution` **27,50 s**); `--benchmark 20` **87,4002 ms/tick** (`11,44 tick/s`); `cmake --install` verificato.
- `linux-clang-release` (Clang 18.1.3): **12/12 CTest superati** in **50,41 s** (`ContinuumNormalResolution` **27,69 s**); `--benchmark 20` **84,8991 ms/tick** (`11,78 tick/s`).
- `linux-asan-ubsan` (Clang 18.1.3 ASan+UBSan, `detect_leaks=1:strict_string_checks=1:halt_on_error=1`): **11/11 CTest superati** in **132,45 s** (`extended` escluso), `--benchmark 15` **195,732 ms/tick**, e `continuum_tests --normal-resolution` standalone superato su tutti e 6 i preset 480×270 in **62,730 s** (`unconverged=0`, max fill `1,00003`, 0 leak/UB).
- ThreadSanitizer (Clang 18.1.3 `-fsanitize=thread -g -O1 -fno-pie -no-pie`, 20 thread): `pixel_sim_tests` **38/38** in **2m46,171s**, `continuum_tests` (**5,468s**), `--accuracy-audit`, `--rotation-audit` e `--normal-resolution` (**4m25,856s**, `62m17,289s` CPU utente) superati con **0 data race**.

## Aggiornamento del 14 novembre: pressione in memoria contigua

Il risolutore delle regioni di liquido disconnesse usa buffer locali contigui e
coefficienti precalcolati per ridurre accessi indiretti e calcoli ripetuti.
Risoluzione, precisione richiesta e rendering restano quelli precedenti.

Mediane di tre esecuzioni alternate, 60 tick a 480?270, CPU:

| Preset | Prima, ms/tick | Dopo, ms/tick | Aumento passi/s |
|---|---:|---:|---:|
| Idrodinamica | 65,7570 | 66,2854 | -0,8% |
| Laboratorio | 78,4213 | 74,0668 | +5,9% |
| Zero-G | 85,2835 | 75,3695 | +13,2% |

Idrodinamica non attiva il percorso ottimizzato: la differenza resta sotto l'1%.
Il miglioramento non basta ancora per raggiungere 60 passi/s nelle scene pesanti.
Dati e hash: `build/compact-pressure-performance.json`. Non sono misure FPS GUI.
La GPU resta disponibile per il momento dei fluidi e per la visualizzazione;
il risolutore della pressione ottimizzato lavora sulla CPU anche in modalit? GPU.

## Aggiornamento del 13 novembre: correzione della capacità

Con il trasporto accurato già introdotto, la correzione cerca prima spazi liberi
superiori a 1e-4 celle e usa poi la soglia fine originale per l'eccesso residuo.
La tolleranza di volume rimane 2e-6; non vengono eliminate quantità di liquido.

Mediane di tre esecuzioni alternate, 60 tick a 480×270:

| Preset | Prima, ms/tick | Dopo, ms/tick |
|---|---:|---:|
| Idrodinamica | 72,3162 | 64,3518 |
| Laboratorio | 79,8721 | 78,1105 |
| Zero-G | 85,9023 | 85,7047 |

Il beneficio è circa l'11% in Idrodinamica, il 2% in Laboratorio e trascurabile
in Zero-G. Questi tempi restano troppo alti per una simulazione interattiva
a 60 passi al secondo. Dati: `build/spare-threshold-performance.json`.
Le verifiche di precisione e lo storico delle prove scartate sono in
[DEBUG_AUDIT_REPORT.md](DEBUG_AUDIT_REPORT.md).

## Confronto iniziale sulla stessa macchina (12 novembre)

| Preset, 60 tick | Prima, ms/tick | Dopo, ms/tick | Accelerazione |
|---|---:|---:|---:|
| Idrodinamica | 161,722 | 74,8567 | 2,16× |
| Laboratorio | 161,762 | 108,608 | 1,49× |
| Zero-G | 144,020 | 132,024 | 1,09× |

Nella prova più lunga di Idrodinamica, a **120 tick**, il costo medio scende
da **197,986 a 77,9193 ms/tick**, circa **2,54×**. La crescita progressiva del
costo del limitatore era particolarmente visibile dopo i primi tick.

Dati completi, hash degli eseguibili e budget di regressione:
`build/performance-comparison.json`. Il dettaglio della prova lunga è in
`build/performance-hydro-120.log`. La copia di riferimento è conservata in
`build/pixel_sim.exe.before-performance.bak`, con SHA256
`6ADDB2FA58D0CDDF3BE977494D6E4321C00F68DEB6A31BE488456461F209F6FB`.

## Cambiamenti mantenuti

- Il limitatore di volume usa instradamento dei residui con push/relabel e
  aggiornamento delle distanze. Le correzioni raggiungono la capacità libera
  senza ripassare proporzionalmente milioni di volte sugli stessi circuiti.
  I flussi corretti trasferiscono quantità, calore ed età delle specie.
- L'aggiornamento dei liquidi raccoglie i contributi in doppia precisione
  prima di memorizzarli nei campi float; le righe sono elaborate in parallelo.
- Il trasporto lavora nel rettangolo occupato, esteso di un numero di celle
  sufficiente per tutti i sottopassi CFL. Il rettangolo comprende anche le
  tracce positive: non viene applicata una soglia che elimini massa.
- La pressione usa MIC(0) e una correzione di Galerkin su basi bilineari
  indipendenti per componente connessa. Il sistema grossolano è limitato a
  128 incognite e alle 16 componenti grandi più estese; l'equazione fine
  continua a comprendere tutte le celle. Spazi mal condizionati usano il
  solo precondizionamento locale. Per forti contrasti di densità rimane il
  percorso SSOR. Il riferimento per MIC è costituito dalle
  [note di Robert Bridson](https://www.cs.ubc.ca/~rbridson/fluidsimulation/fluids_notes.pdf).
- Maschere e coefficienti della viscosità sono costruiti una volta per passo
  e riutilizzati nelle **12 iterazioni**. Le facce ferme e le zone senza
  diffusione evitano il lavoro ripetuto.
- Le reazioni riutilizzano gli indirizzi dei canali di tutte le specie,
  compresi i prodotti inizialmente assenti. Restano attive le reazioni dei
  componenti minoritari delle miscele.
- La Release abilita l'ottimizzazione tra unità di compilazione, quando
  supportata dalla toolchain. La build locale usa anche
  `ELEMENTA_NATIVE_CPU=ON` per questo processore. Il valore predefinito nel
  progetto è `OFF`, adatto alle build destinate ad altri processori.

La griglia, il passo temporale e la resa grafica sfumata sono mantenuti.
I controlli continuano a verificare compattezza, quantità, calore, pareti,
gravità inversa, reazioni e positività. Il limite originale di tolleranza
della pressione resta disponibile per le miscele; nelle altre condizioni
il runtime usa una tolleranza più stretta.

## Verifica

- Release Windows: **9/9 target CTest superati**, inclusi i sei preset
  a 480×270 per 60 tick. Log:
  `build/win-clang-release/Testing/Temporary/LastTest.log`.
- Build generica con `ELEMENTA_WARNINGS_AS_ERRORS=ON`, IPO e tuning nativo
  disattivati: **8/8 test non estesi superati**.
- ASan/UBSan, GCC 12, Docker Desktop locale `desktop-linux`, sorgenti in sola
  lettura: `ContinuumTransportTests` superato in **6,07 secondi**.
  Log: `build/performance-sanitizers.log`.
- Aggiunti casi con grandi camere disconnesse e contrasti di densità; il test
  verifica che il risolutore grossolano sia effettivamente esercitato.
- Aggiunta una vasca completamente piena soggetta a correnti arbitrarie,
  con parete di una cella: volume e specie conservati, risultato seriale e
  parallelo identico per quantità, calore ed età.
- Catture della Release su RTX 4070 Ti, shader OpenGL 3.3 attivi:
  [Idrodinamica a 120 tick](build/performance-hydro.png) e
  [Laboratorio a 60 tick](build/performance-lab.png), ispezionate dopo la build.
- `build/pixel_sim.exe` e `build/win-clang-release/pixel_sim.exe` sono
  sincronizzati: SHA256 identico e avvio CLI della copia principale verificato.

## Ripetere il confronto

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-performance.ps1 `
  -Exe .\build\win-clang-release\pixel_sim.exe `
  -BaselineExe .\build\pixel_sim.exe.before-performance.bak -Ticks 60
```

Lo script esegue le prove in sequenza, salva il JSON e restituisce un errore
se una scena peggiora di oltre il **10%** rispetto all'eseguibile di riferimento.
La policy PowerShell viene impostata soltanto per quel processo.

## Limiti rimasti

Zero-G con molte specie e reazioni resta pesante. La GPU gestisce il rendering
OpenGL; la fisica è ancora sulla CPU. Queste misure non promettono 60 FPS.
I risultati dipendono da scena, numero di tick, hardware e carico della macchina.
