# Benchmark

## Requirements
- Build `DirectXSplatBench`.
  ```bash
  $ cmake -S . -B build/bench -DDIRECTXSPLAT_BUILD_BENCHES=ON -DDIRECTXSPLAT_BUILD_TESTS=OFF
  $ cmake --build build/bench --config Release --target DirectXSplatBench
  ```
- Install `torch` with a CUDA version matching your local setup.
- Then install `gsplat` and other dependencies.
  ```bash
  $ pip install -r ./benches/requirements.txt
  ```

## Usage
```bash
$ python ./benches/bench.py --target all --mode both --ply_path models/bicycle/point_cloud/iteration_30000/point_cloud.ply --colmap_path datasets/mipnerf360/bicycle --scale 4
```

## Examples
```bash
$ python .\benches\bench.py --ply_path models\train\point_cloud\iteration_30000\point_cloud.ply --camera_json models\train\cameras.json --scale 1 --target directxsplat --mode hot-render --no_psnr --build_dir build\bench
...
GPU FPS: 442.69

$ python .\benches\bench.py --ply_path models\train\point_cloud\iteration_30000\point_cloud.ply --camera_json models\train\cameras.json --scale 1 --target gsplat --mode hot-render --no_psnr
...
GPU FPS: 189.63

$ python .\benches\bench.py --ply_path models\bicycle\point_cloud\iteration_30000\point_cloud.ply --colmap_path datasets\mipnerf360\bicycle --scale 4 --target gsplat-radius-sweep --target_psnr 19.17 --radius_clips 0.0,0.25,0.5,1.0,1.5,2.0,3.0,4.0
...
radius_clip 1.50, PSNR: 19.17 +/- 1.60, FPS: 177.26
```

## Results
- Test environment:
  - DirectXSplat [`02a99d7`](https://github.com/pbkx/DirectXSplat/commit/02a99d73bdda11bc8ebdaec573ed8acf40c01612) with the fence fix in [DirectXSplatBench](directxsplat_bench.cpp), January 1, 2027
  - NVIDIA GeForce RTX 4070 SUPER, 12282 MiB VRAM
  - NVIDIA driver 621.47
  - CUDA UMD 13.5
  - AMD Ryzen 7 7800X3D 8-Core Processor
  - CPU memory 32GB
  - Windows 11 Home 26H2, build 26300
  - Python 3.10.20
  - CUDA toolkit compiler not on PATH
  - CMake 4.2.0
  - MSVC 19.44, Windows SDK 10.0.28000.0, Release x64
  - torch 2.4.0+cu124
  - torch CUDA 12.4
  - gsplat 1.5.3+pt24cu124
- Notes:
  - FPS is resident-scene, single-camera GPU render throughput.
  - FPS in the tables is the median of three runs.
  - Scene loading, initial upload, warmup, CPU readback, UI, and presentation are excluded from FPS.
  - Quality/PSNR is evaluated separately over the same camera set when reference images are available.
  - PSNR is the mean +/- standard deviation in dB over all COLMAP views, including training views.
  - DirectXSplat creates one uploaded scene before warmup and destroys it after timing and quality finish.
  - DirectXSplat uses `PrepareSceneForRender(...)` and `Render(...)` for each timed camera.
  - gsplat keeps Gaussian tensors and cameras resident on CUDA before timing.
  - gsplat is run with one camera per `gsplat.rasterization()` call; DirectXSplat has no chunk-size parameter in this benchmark.
  - Matched-quality gsplat results start with the listed `radius_clip` values, then refine the bracket and report the closest tuned PSNR row.
  - Matched-quality delta is `gsplat PSNR - DirectXSplat PSNR`.
  - Tuned gsplat PSNR is within 0.05 dB of DirectXSplat on bicycle, garden, stump, and treehill.
  - Antialiasing on, SH degree = 3.
  - Warmup sweeps = 2.
  - Measurement sweeps = 5.
  - near = 0.1.
  - far = 1000.

## Dataset
  | Dataset  | #imgs | scale | resolution | #points |
  |:---------|:-----:|:-----:|:----------:|--------:|
  | bicycle  | 194   |     4 |   1237x822 | 6131954 |
  | bonsai   | 292   |     2 |  1559x1039 | 1244819 |
  | counter  | 240   |     2 |  1558x1038 | 1222956 |
  | drjohnson| 263   |     1 |   1332x876 | 3405153 |
  | flowers  | 173   |     4 |   1256x828 | 3636448 |
  | garden   | 185   |     4 |   1297x840 | 5834784 |
  | kitchen  | 279   |     2 |  1558x1039 | 1852335 |
  | playroom | 225   |     1 |   1264x832 | 2546116 |
  | room     | 311   |     2 |  1557x1038 | 1593376 |
  | stump    | 125   |     4 |   1245x825 | 4961797 |
  | train    | 301   |     1 |    980x545 | 1026508 |
  | treehill | 141   |     4 |   1267x832 | 3783761 |
  | truck    | 251   |     1 |    979x546 | 2541226 |

## Default Benchmark Result
  | Implementation | Dataset  | PSNR | FPS |
  |:---------------|:---------|:----:|---:|
  | DirectXSplat | bicycle  | 19.17 +/- 1.70 | **479.07** |
  | gsplat       | bicycle  | **19.18 +/- 1.60** | 168.60 |
  | DirectXSplat | bonsai   | 30.11 +/- 1.89 | **745.23** |
  | gsplat       | bonsai   | **30.91 +/- 2.35** | 296.83 |
  | DirectXSplat | counter  | 28.65 +/- 1.44 | **537.40** |
  | gsplat       | counter  | **29.35 +/- 1.40** | 209.96 |
  | DirectXSplat | drjohnson| 33.30 +/- 2.66 | **590.16** |
  | gsplat       | drjohnson| **34.35 +/- 3.01** | 252.87 |
  | DirectXSplat | flowers  | 19.29 +/- 0.87 | **665.08** |
  | gsplat       | flowers  | **19.80 +/- 0.75** | 203.26 |
  | DirectXSplat | garden   | **18.99 +/- 0.75** | **436.14** |
  | gsplat       | garden   | 18.96 +/- 0.74 | 139.49 |
  | DirectXSplat | kitchen  | 29.22 +/- 1.77 | **408.72** |
  | gsplat       | kitchen  | **29.69 +/- 1.88** | 130.18 |
  | DirectXSplat | playroom | 33.56 +/- 2.68 | **748.48** |
  | gsplat       | playroom | **34.56 +/- 3.14** | 313.82 |
  | DirectXSplat | room     | 30.80 +/- 1.56 | **628.94** |
  | gsplat       | room     | **32.37 +/- 1.88** | 263.91 |
  | DirectXSplat | stump    | 23.89 +/- 1.84 | **574.78** |
  | gsplat       | stump    | **24.06 +/- 1.83** | 205.42 |
  | DirectXSplat | train    | 20.87 +/- 2.14 | **929.95** |
  | gsplat       | train    | **22.29 +/- 2.41** | 315.37 |
  | DirectXSplat | treehill | 20.25 +/- 2.63 | **593.49** |
  | gsplat       | treehill | **20.30 +/- 2.70** | 209.49 |
  | DirectXSplat | truck    | 19.71 +/- 1.57 | **800.62** |
  | gsplat       | truck    | **20.59 +/- 1.66** | 285.76 |

## Tuned Benchmark Result
  | Dataset | DirectXSplat PSNR | DirectXSplat FPS | gsplat radius_clip | gsplat PSNR | delta | gsplat FPS |
  |:--------|:-----------------:|-----------------:|:------------------:|:-----------:|------:|-----------:|
  | bicycle   | 19.17 +/- 1.70 | 479.07 | 1.5000 | 19.17 +/- 1.60 | +0.002 | 177.26 |
  | bonsai    | 30.11 +/- 1.89 | 745.23 | 3.0000 | 29.87 +/- 2.16 | -0.239 | 332.76 |
  | counter   | 28.65 +/- 1.44 | 537.40 | 4.2663 | 28.79 +/- 1.32 | +0.146 | 237.64 |
  | drjohnson | 33.30 +/- 2.66 | 590.16 | 5.0190 | 33.09 +/- 3.21 | -0.205 | 300.13 |
  | flowers   | 19.29 +/- 0.87 | 665.08 | 3.0000 | 18.98 +/- 0.74 | -0.309 | 301.21 |
  | garden    | 18.99 +/- 0.75 | 436.14 | 0.2500 | 18.96 +/- 0.74 | -0.030 | 139.83 |
  | kitchen   | 29.22 +/- 1.77 | 408.72 | 3.0000 | 28.93 +/- 2.02 | -0.287 | 156.90 |
  | playroom  | 33.56 +/- 2.68 | 748.48 | 4.0000 | 33.42 +/- 3.38 | -0.141 | 357.13 |
  | room      | 30.80 +/- 1.56 | 628.94 | 5.4041 | 30.72 +/- 2.18 | -0.076 | 298.45 |
  | stump     | 23.89 +/- 1.84 | 574.78 | 2.0000 | 23.86 +/- 1.87 | -0.039 | 236.44 |
  | train     | 20.87 +/- 2.14 | 929.95 | 5.2661 | 20.98 +/- 2.24 | +0.113 | 519.64 |
  | treehill  | 20.25 +/- 2.63 | 593.49 | 1.0000 | 20.30 +/- 2.70 | +0.046 | 217.00 |
  | truck     | 19.71 +/- 1.57 | 800.62 | 3.0000 | 19.98 +/- 1.75 | +0.270 | 382.71 |
