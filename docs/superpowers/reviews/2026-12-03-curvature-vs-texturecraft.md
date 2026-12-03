# Curvature: TextureCraft vs наша реализация

**Дата:** 2026-12-03  
**Режим:** read-only, без сборки, без изменения кода  
**Наш commit:** `d60262f73127a04fcb81b5169c8e3c57e9d1d05f`  
**TextureCraft:** GitHub `storytold/texturecraft`, ветка `main`, локально распакованный архив на момент исследования.

---

## 0. Краткий вывод

Главная причина расхождения — не «у нас проще», а **разная математическая роль слайдеров**:

- TextureCraft считает **независимый отклик каждого радиуса** `r`: `response_r = blur_r(curvature − 0.5) · 2√2·r`, затем собирает edges/cavities через **screen/union accumulation**. Вес — это абсолютная сила деталей данного масштаба.
- Мы считаем **телескопическую пирамиду**: `L7 + Σ w_k (L_k − L_{k+1})`. При дефолтных `w_k = 1` вся сумма тождественно равна `L0`, то есть **лестница не влияет вообще**. Изменение одного веса добавляет/убирает не «силу масштаба», а **биполярную разность двух блюров** — контур/ореол, а не заливку широкой формы.
- Наш **Global Blur** — сдвиг индекса лестницы **до** Mode, а у TextureCraft — настоящий пост-блюр **после** собранной маски, линейный по радиусу (0…72 px at 2K).
- Наш **Global Balance** — `clamp(value + balance)`, у TextureCraft — растяжение диапазона (`GeneratorGlobal::apply`).
- Наш **Micro** — только normal-атлас, четыре tap’а, **после** полос, один масштаб. У TextureCraft — height и/или normal, Sobel/divergence, **до** построения уровней, поэтому micro тоже многомасштабный.
- Наш дефолтный бейк — **Pointiness**, у TextureCraft по умолчанию **ray-based Mesh curvature**. Это разный входной сигнал ещё до генератора.

Если нужно быстро получить «поведение SP», в первую очередь менять надо **формулу полос и defaults**, затем **порядок Global Blur/Balance**, затем **построение уровней** (полноразмерные малые радиусы, 3 box pass, padding, int16, масштабирование радиусов от 2K), затем **micro height** и **базовый бейк**.

---

## 1. Алгоритм TextureCraft по шагам

### 1.1. Базовая curvature-карта

В TextureCraft два метода (`crates/core/src/bake/curvature_method.rs:3-8`): `NormalMap` и `Mesh` (default — `Mesh`).

#### Mesh-метод (default)

Это не pointiness, а трассировка лучей по геометрии. Основные константы — `crates/bake/src/map/curvature.rs:8-20`:

- `RING_COUNT = 4`;
- `WALL_RADIUS_TEXELS = 1.5`;
- `CONCAVE_WEIGHT = 1.5`;
- `LOW_POLY_CONVEX_WEIGHT = 1.5`, `HIGH_POLY_CONVEX_WEIGHT = 0.5`;
- `LOW_POLY_CURVATURE_RADIUS_RATIO = 0.003`, `HIGH_POLY... = 0.0007`;
- `LOW_POLY_CURVATURE_WEIGHT = 1.3`, `HIGH_POLY... = 1.6`;
- `HARD_EDGE_NORMAL_CHANGE_THRESHOLD = 0.05`;
- `GENTLE_CURVATURE_THRESHOLD = 0.1`.

Радиусы четырёх колец (`curvature.rs:92-95`):

```text
r0 = r1 = walls · texel
r2 = spread
r3 = tuning.true_radius
```

где `walls = 1.5 · radius_scale`, `spread = sampling_radius · 4.0` в мировых единицах (`curvature.rs:52-71`).

Лучи (`curvature.rs:101-121`):

- ring 0 — «над» поверхностью, касательные лучи, `origin = pos + N·0.15r`, `max_distance = r`;
- ring 1 — «под» поверхностью, `origin = pos − N·0.15r`, `max_distance = r`;
- ring 2/3 — вертикальные лучи сверху вниз из точек, сдвинутых по касательной на `r` и по нормали на `0.25r`, `max_distance = 2.25r`.

Wall-вклад (`curvature.rs:138-150`):

```text
wall = Σ_hits (1 − t/r) · upright · hard / hits_count
upright = sqrt(max(0, 1 − dot(tri_normal, N)²))
hard    = clamp((1 − dot(shaded_normal, N)) / 0.05, 0, 1)
```

Spread-вклад (`curvature.rs:152-174`): усредняется `(normal_hit − normal_surface)·direction` по попаданиям; отдельно считается «faces»-версия по треугольным нормалям.

Итог (`curvature.rs:176-200`):

```text
above = wall(ring0, ...)
below = wall(ring1, ...)
(shading, _)      = spread(ring2)
(true_shading, true_faces) = spread(ring3)

value = −above·1.5
      + max(below − above, 0)·tuning.convex
      + shading·0.5
      + tight(agreed(true_shading, true_faces)·tuning.true_strength)

value = clamp(value·2, −1, 1)
```

где `tight(v) = sign(v)·max(|v| − 0.1, 0)` (`curvature.rs:215-217`), `agreed` — минимум модулей с общим знаком (`curvature.rs:219-221`).

Нормализация в 0…1 (`crates/bake/src/map/normalization.rs:67-75`):

- при `auto_tonemapping` (по умолчанию, см. `MeshCurvatureSettings`) диапазон симметричен `[−max|value|, +max|value|]`, нейтраль `0.5`;
- иначе `[value_min, value_max]`;
- результат: `0.5 + 0.5·…` через `(value − lower)/(upper − lower)`.

То есть меш-карта автоматически нормируется **по тайлу**, что важно для UDIM.

#### NormalMap-метод

`crates/bake/src/map/normal_curvature.rs:54-67`:

```text
slope = 3.0 · min(tile_w, tile_h)/2048 · 2^((details − 0.5)·4)

turn_x = average_121( dN/dx · surface_dir_x )
turn_y = average_121( dN/dy · surface_dir_y )
curvature = turn_x + turn_y

value = 0.5 + 0.5·tanh(2·slope·curvature)
```

`details` по умолчанию `0.5` (`crates/core/src/bake/normal_map_curvature_settings.rs:12-19`), то есть `2^0 = 1`. Есть отдельная обработка швов (`enable_seams`, `seams_intensity`).

### 1.2. Уровни (blur sizes)

Ключевой файл — `crates/compose/src/curvature_sizes.rs`.

Радиусы (`curvature_sizes.rs:13-14`):

```text
LEVEL_RADII = [1, 2, 4, 8, 16, 32, 64, 128]  // texels at 2K
```

Первые семь — это `CurvatureDetail::SIZES[1..]`; восьмой (128) нужен wear-генераторам для сглаживания края (`curvature_sizes.rs:488-490`).

Что хранится (`crates/compose/src/curvature_size_level.rs:1-12`):

```rust
struct CurvatureSizeLevel {
    step: u32,          // во сколько раз уровень грубее карты
    width, height: u32,
    block: (u32,u32),   // размер UV-тайла в texels уровня
    deviation: Vec<i16>,// (curvature − 0.5) · 65534
}
```

`DEVIATION_SCALE = i16::MAX · 2 = 65534` (`curvature_size_level.rs:1-2`). То есть знаковое отклонение от 0.5 хранится в int16, нейтраль — 0.

Построение (`curvature_sizes.rs:74-111`):

1. Строится `DilationMap::in_rectangular_blocks(covered, width, height, None, block)` — padding внутри каждого UV-блока. Для непокрытых texel’ов берётся ближайший покрытый (`curvature_sizes.rs:75`).
2. `deviation[i] = curvature[padding.src[i]] − 0.5`, для `NONE` — `0.0` (`curvature_sizes.rs:76-77`).
3. Для каждого уровня:
   - `radius = round(size · block_width / 2048).max(1)` — радиус масштабируется от 2K к ширине блока (`curvature_sizes.rs:92-93`);
   - `step = max(radius/2, 1).next_power_of_two()`, затем уменьшается, пока не делит и `block_width`, и `block_height` (`curvature_sizes.rs:94-99`);
   - блюр выполняется **отдельно для каждого UV-блока**, с чтением только внутри блока (`curvature_sizes.rs:101-107`);
   - `blur_block` делает 3 box pass’а (см. `BLUR_BOX_PASSES = 3` в `crates/compose/src/eval.rs:1358-1359`) и делит на «долю окна внутри блока», чтобы край не терял силу (`curvature_sizes.rs:197-236`);
   - `coarsen` усредняет `step × step` и квантует в int16 (`curvature_sizes.rs:238-253`).

GPU-путь строит те же уровни в `crates/render/src/shaders/curvature_sizes.wgsl`:

- `pad_curvature` — nearest covered внутри блока (`:174-185`);
- `blur_curvature` — 3 прохода по X и 3 по Y, running sum, с компенсацией (`:218-250`);
- `coarsen_curvature` — усреднение с edge weights и int16 (`:253-268`);
- `plan_atlas`/`level_step` на Rust-стороне (`crates/render/src/gpu_curvature.rs:34-95`) повторяют `radius`/`step`;
- в `curvature_gpu.rs:146-173` видно `for pass in 0..BOX_PASSES * 2` и последующий `coarsen`.

Кэш: `CACHE_BYTES = 256 << 20`, `CACHE_MAPS = 16`, LRU по `Weak<Vec<f32>>` (`curvature_sizes.rs:28-32, 115-158`). Уровни строятся **только для нужных весов** (`curvature_sizes.rs:88-90`; какие нужны — `CurvatureDetail::blurred_sizes_in_use`, `crates/core/src/layer/curvature_detail.rs:27-29`).

Сэмплирование уровня — билинейное, но **с clamp внутри UV-блока**, чтобы интерполяция не переходила в соседний тайл (`curvature_size_level.rs:16-36`; GPU-аналог — `crates/render/src/shaders/curvature_sample.wgsl:10-29`).

### 1.3. Формула вклада размеров в `generator_curvature`

Размеры и веса (`crates/core/src/layer/curvature_detail.rs:13-34`):

```text
SIZES        = [0, 1, 2, 4, 8, 16, 32]  // texels at 2K
BROAD_WEIGHTS= [1.0, 0.85, 0.7, 0.55, 0.4, 0.25, 0.15]
EDGE_WEIGHTS = [1.0, 0.8, 0.5, 0.25, 0.1, 0.0, 0.0]
```

`SIZES[0] = 0` — сама карта; `SIZES[1..]` — блюры радиусов 1…32. Веса — **0…1**, это абсолютная сила отклика.

CPU-формула (`crates/compose/src/eval.rs:4029-4058`):

```text
edges = 0
cavities = 0

for i in 0..6:
    if i == 0:
        response = (curvature − 0.5) · 2.0
    else:
        response = level[i−1] · (2·√2 · SIZES[i])

    w = clamp(weight[i], 0, 1)
    edges    = 1 − (1 − edges)    · (1 − w · clamp( response, 0, 1))
    cavities = 1 − (1 − cavities) · (1 − w · clamp(−response, 0, 1))

edges    = 1 − (1 − edges)    · (1 − max(micro, 0))
cavities = 1 − (1 − cavities) · (1 + min(micro, 0))
```

GPU-формула — `crates/render/src/shaders/composite_curvature_detail.wgsl:1-30`, идентична:

```wgsl
let size = f32(1u << (i - 1u));
response = generator_level_at(...) * (2.8284271247461903 * size);
edges    = 1.0 - (1.0 - edges) * (1.0 - weight * clamp(response, 0.0, 1.0));
cavities = 1.0 - (1.0 - cavities) * (1.0 - weight * clamp(-response, 0.0, 1.0));
```

Константы `2.0` и `2√2` — в `eval.rs:685-688`:

```text
MAP_GAIN = 2.0
GAIN_PER_DETAIL_TEXEL = 2.0 * SQRT_2 = 2.828427...
```

**Зачем `2.828 · size`:** это эмпирический gain, компенсирующий затухание отклика после блюра: чем больше радиус, тем сильнее размазывается отклонение, и без множителя широкие уровни почти не давали бы вклада. `2√2` — фит по эталону, точный вывод в коде не документирован (`uncertain` в смысле «почему именно 2√2, а не другая калибровка»). Важно, что gain **линейно растёт с радиусом**, поэтому широкий уровень может дать сильный отклик даже на слабом среднем отклонении.

`i == 0` не умножается на размер: это сама карта, `MAP_GAIN = 2` переводит `0.5±0.5` в `0…1` относительно нейтрали.

### 1.4. Сборка edges/cavities и Mode

Сборка — не сумма, а **screen/union**:

```text
edges    = 1 − Π_i (1 − w_i · positive_i)
cavities = 1 − Π_i (1 − w_i · negative_i)
```

Это вероятностное «ИЛИ»: каждый масштаб может только добавить белого, но не погасить другой. Поэтому несколько масштабов одного края складываются в более плотный/широкий край, а не в сумму с перелётом.

Mode (`composite_curvature_detail.wgsl:25-30`; CPU — `eval.rs:4030-4038`):

```text
Edges   -> edges
Cavities-> cavities
Both    -> 1 − (1 − edges)(1 − cavities)
Raw     -> 0.5 + 0.5·(edges − cavities)
```

Важно: `Raw` — это **не исходная curvature**, а нормированная разность уже собранных edges/cavities. `Both` — union, а не `abs`.

### 1.5. Micro details: где и как

Micro добавляется **до построения уровней**, к сырой curvature:

- CPU: `MicroCurvature::curvature = base_curvature + term` (`crates/compose/src/micro_detail/micro_curvature.rs:23-40`);
- затем `CurvatureSizes::of_map(..., &micro.curvature, ...)` (`crates/compose/src/generator_maps.rs:33-40`);
- GPU: `generator_p2_micro.wgsl` `adjust_bake` добавляет term в `bake.y` **до** `curvature_sizes` (`:338-348`); `micro_gpu.rs:275-291` строит этот adjusted bake, а `gpu_compositor.rs:602-626` передаёт его в `CurvatureGpu::build`.

Формула term (`crates/compose/src/micro_detail/mod.rs:124-182`):

```text
(type)          offset   height_gain   normal_gain
Standard        0.00876  12.36         9.49
Sobel           0.0      5.72          4.46
Smooth         −0.00332   0.969        34.2

texel_scale = size.width / REFERENCE_TILE_TEXELS
term = offset everywhere

if height:
    Standard/Sobel:
        strength = 5.9 · height_intensity · texel_scale
        slope = sobel(heights)
        tilted = normalize(−strength·slope_x, −strength·slope_y, 1)
        detail = divergence(tilted)              // (dx+dy)·texel_scale
    Smooth:
        detail = mean_{sigma in [1,2,4,8,16,32,64]} (height − gaussian_blur_sigma(height))
    term += detail · curvature_intensity · height_gain

if normal:
    term += divergence(normal_x, normal_y) · curvature_intensity · normal_gain
```

`divergence` — Sobel по каждой компоненте, затем `(dx + dy) · texel_scale` (`mod.rs:180-183`). `SMOOTH_SIGMAS` — `mod.rs:33`. `HEIGHT_NORMAL_STRENGTH = 5.9` — `mod.rs:30`.

По умолчанию micro выключен (`MicroDetails::defaults`: `enabled: false`), тип `Sobel`, `curvature_intensity = 1.0` (диапазон 0…5), `height_intensity = 1.0` (0…10), `ao_radius = 0.3`, `ao_depth = 0.05` (`crates/core/src/layer/micro_details.rs:60-90`). `curvature_intensity` — не lerp, а множитель добавляемого signed term.

### 1.6. Global Blur / Balance / ramp

В TextureCraft они есть, но **общие для всех генераторов**, не специфичные для Curvature:

`crates/core/src/layer/generator_global.rs:3-55`:

```text
blur    ∈ 0…1, radius = blur · 72 texels at 2K
balance ∈ 0…1, 0.5 neutral
contrast∈ 0…1, 0 neutral
```

`GeneratorGlobal::apply` (`generator_global.rs:36-51`):

```text
low  = max(1 − 2·balance, 0)
high = min(2 − 2·balance, 1)
middle = (low+high)/2
keep = 1 − contrast
low'  = middle − (middle−low)·keep
high' = middle + (high−middle)·keep
value' = clamp((value − low')/(high'−low'), 0, 1)
```

То есть balance — **растяжение диапазона** (ниже 0.5 тёмное уходит в чёрный, светлое растягивается), а не сдвиг с клампом.

Порядок в CPU (`crates/compose/src/eval.rs:2080-2123`):

1. generator ramp (внутри — signal, Mode, smoothstep `Generator::shape`);
2. section controls;
3. texture blend;
4. **global blur** (`eval.rs:2111`, `blur_over_cover`, 3 box pass’а);
5. `finish_generator`: balance/contrast → invert → offset (`eval.rs:2202-2206`).

GPU-финиш — `composite_generators.wgsl:75-92`: тот же range-remap, затем invert и offset.

Дополнительно у `Generator` есть `level`/`softness` и smoothstep (`crates/core/src/layer.rs:1141-1143, 1335-1342, 1372-1382`). Для Curvature defaults: `level = 0.5`, `softness = 0.5`, `noise = 0`. То есть по умолчанию выход проходит через `smoothstep(signal)` (`shape`: `t = (s − 0)/1`, `v = t²(3−2t)`). У нас такого общего level/softness в формуле Curvature нет.

### 1.7. Defaults и диапазоны TextureCraft

| Параметр | Значение | Диапазон | Источник |
|---|---:|---:|---|
| Mode | Edges | 4 режима | `curvature_detail.rs:32-35`, `curvature_mode.rs:5-18` |
| Sizes | `[0,1,2,4,8,16,32]` | — | `curvature_detail.rs:15` |
| Weights default | `[1, .85, .7, .55, .4, .25, .15]` | 0…1 | `curvature_detail.rs:18` |
| Edge Wear weights | `[1, .8, .5, .25, .1, 0, 0]` | 0…1 | `curvature_detail.rs:21` |
| Global Blur | 0 | 0…1 (→0…72 px at 2K) | `generator_global.rs:16-18, 53-56` |
| Global Balance | 0.5 | 0…1 | `generator_global.rs:53-56` |
| Global Contrast | 0 | 0…1 | `generator_global.rs:53-56` |
| Level / Softness | 0.5 / 0.5 | — | `layer.rs:1335-1342` |
| Micro enabled | false | — | `micro_details.rs:60-75` |
| Micro type | Sobel | Standard/Sobel/Smooth | `micro_details.rs:64` |
| Micro curvature intensity | 1.0 | 0…5 (Curvature) | `micro_details.rs:60-75, 118-124` |
| Micro height intensity | 1.0 | 0…10 | `micro_details.rs:60-75` |

---

## 2. Наш алгоритм по шагам

### 2.1. Базовая curvature-карта

У нас два метода, и **default — Pointiness** (`source/blender/makesdna/DNA_material_types.h:1625, 2614`):

- `MA_MESH_MAP_CURVATURE_POINTINESS = 0` — default;
- `MA_MESH_MAP_CURVATURE_NORMAL_FILTER = 1`.

#### Pointiness

Бейк добавляет `Geometry > Pointiness` как emission source (`source/blender/blenkernel/intern/mesh_maps/mesh_maps_bake.cc:369-384`). Это атрибут Cycles, а не наш ray-алгоритм. Он сглаженный, завязан на усреднение по соседним вершинам/граням и **не даёт таких острых wall-краёв, как ray-метод TextureCraft**. Точная формула — внутри Cycles, не в этом файле (`uncertain` в деталях, но поведение — гладкая convexity-карта).

#### Normal Filter

`mesh_maps_bake.cc:1620-1724`:

- декодирует tangent normal (с DirectX-инверсией green при необходимости): `n = rgba·2 − 1` (`:1642-1647`);
- для каждого texel’а берёт центральные разности `x ± r`, `y ± r`, при отсутствии одной стороны — одностороннюю (`:1659-1706`);
- `div_u = (n_right.x − n_left.x)/(2r)`, `div_v = (n_up.y − n_down.y)/(2r)`;
- `curvature = clamp((div_u + div_v)·scale, −1, 1)`;
- `value = 0.5 + 0.5·curvature` (`:1714-1721`).

Радиус и scale — параметры бейка; авто-нормировки по тайлу, как в TextureCraft, нет.

### 2.2. Уровни

`source/blender/blenkernel/intern/mesh_maps/mesh_maps_curvature_levels.cc`.

- `PAINT_LAYERS_CURVATURE_LEVELS_NUM = 7` (`BKE_paint_layers.hh:4678`); L0 — атлас, L1…L7 — копии.
- Размер: `curvature_level_size(atlas_size, level) = max(4, atlas_size >> level)` (`:51-54, 138-141`).
- Каждый уровень строится **напрямую из атласа**, не каскадом: `level_build(..., *slot.image, level)` (`:301-336, 382-396`). Комментарий прямо говорит, что цепочка «уровень из предыдущего» дала бы двойное усреднение (`:382-383`).
- Фильтр — один box/area-average: для каждого dest texel’а усредняется прямоугольник source, покрывающий его (`:185-238`, особенно `:210-231`).
- Формат — **8-битное Non-Color изображение**, `depth 32`, `floatbuf = false` (`:269-297`, особенно `:279-289`). Это 4 байта на texel (RGBA8), значение 0…1, нейтраль 0.5 квантуется в 128/255.
- Padding/coverage: builder **не знает про coverage**. Он читает весь тайл атласа, включая margin/фон. У бейка есть margin/dilate (`mesh_maps_bake.cc:1305-1384`), но лестница сама не делает nearest-padding и не нормирует край блока.
- UDIM/форма: требуется квадратный атлас и одинаковые размеры тайлов; иначе `CurvatureLevelsRefusal::NotSquare` / `TileSizesDiffer`, и лестница не строится (`:56-91`). Все полосы тогда падают на L0.
- Все 7 уровней строятся сразу при `ensure`, по всем тайлам (`:382-396`, `:326-333`).

Радиусы: L1 — box 2×2, L2 — 4×4, …, L7 — 128×128. В texels at 2K это примерно радиусы `[1,2,4,8,16,32,64]`, то есть **номинально те же первые семь радиусов, что у TextureCraft**. Но:
- у нас это один box pass, а не 3 box pass;
- у нас уровень сразу decimated (L1 — half-res), а TextureCraft для radius 1 и 2 хранит **full-res**;
- у нас радиусы **не масштабируются от 2K**: `atlas_size >> level` всегда даёт 2× downsample, поэтому на 4K L7 — это 128 texels, то есть 32 px в 2K-эквиваленте; у TextureCraft уровень radius 64 при 4K — это `64·4096/2048 = 128` texels, то есть 64 px в 2K-эквиваленте. На 2K обе лестницы совпадают по радиусу, на 4K наша покрывает вдвое меньший физический масштаб. Это делает её **resolution-dependent** в физическом смысле.

### 2.3. Формула полос

`source/blender/blenkernel/intern/paint_layers/paint_layers_kind.hh:767-835`.

Обозначим уровни `L0…L7` (`L0` — атлас, `L1…L7` — копии). Tent-вес (`:780-792`):

```text
tent(j, x) = max(0, 1 − |j − x|)
```

Для последнего уровня `j = 7` виртуальные уровни `8…14` складываются в него, чтобы сумма весов всегда была 1 (`:782-791`).

Сдвиг от Global Blur (`:814-829`):

```text
shift = blur · 7
L(x) = Σ_j tent(j, x) · L_j

value = L(7 + shift) + Σ_{k=0..6} w_k · ( L(k + shift) − L(k+1 + shift) )
```

Здесь `w_k` — веса Sharp…Huge (`paint_layers_kind_generators.cc:418-424`).

Свойства:

- при всех `w_k = 1`: `value = L(shift)`; при `blur = 0` это ровно `L0`;
- при всех `w_k = 0`: `value = L(7 + shift)`; при `blur = 0` это `L7`;
- изменение одного `w_k` добавляет `(w_k − 1)·(L_k − L_{k+1})` — **биполярную разность двух блюров**.

GPU строит ту же формулу узлами (`paint_layers_generate_build_generator.cc:1025-1163`), CPU — `paint_material_composite_generator.cc:377-408` через `paint_layer_generator_curvature_bands`.

### 2.4. Mode

`paint_layers_kind.hh:737-750`:

```text
Edges        -> max((c − 0.5)·2, 0)
Cavities     -> max((0.5 − c)·2, 0)
Dual         -> abs(c − 0.5)·2
Unprocessed  -> c
```

Mode применяется к **одному скалярному** `c` после полос и micro (`paint_layers_generate_build_generator.cc:1381-1385`; CPU — `paint_material_composite_generator.cc:447-448`).

### 2.5. Micro

`paint_layers_generate_build_generator.cc:1220-1379`; CPU — `paint_material_composite_generator.cc:410-445`; формула — `paint_layers_kind.hh:842-852`.

Используется **только вторичный World Normal атлас** (spec: `paint_layers_generator.cc:60`, `secondary = MA_MESH_MAP_NORMAL_WORLD`). Height-пути нет.

Алгоритм:

```text
r_eff = micro_radius · (1 + 1.0 · global_blur · 7)
taps: (u ± r_eff, v), (u, v ± r_eff)

du = (right.r·2−1) − (left.r·2−1)   = 2·(right.r − left.r)
dv = (up.g·2−1)   − (down.g·2−1)    = 2·(up.g − down.g)

micro = 0.5 + 0.5·clamp((du + dv)·micro_scale, −1, 1)
c = c_bands + (micro − c_bands)·clamp(micro_intensity, 0, 1)
```

То есть micro:
- **после** полос;
- один масштаб (радиус в UV, не в texels);
- только normal, без height/divergence;
- смешивается lerp’ом к нейтрали 0.5, а не добавляет signed term с gain;
- Global Blur влияет только через `r_eff`, а не через общий блюр маски.

### 2.6. Хвост и Global

`paint_layers_kind.hh:721-729`:

```text
shaped = clamp(value + brightness, 0, 1)
shaped = clamp((shaped − 0.5)·contrast + 0.5, 0, 1)
shaped = invert ? 1 − shaped : shaped
```

Затем Global Balance — `clamp(shaped + balance, 0, 1)` (`paint_layers_kind.hh:831-835`; build — `paint_layers_generate_build_generator.cc:1400-1424`).

Global Blur у нас — **не пост-блюр**, а `shift` в лестнице (см. 2.3). То есть он применяется до Mode и до contrast/brightness/invert.

### 2.7. Наши defaults

`paint_layers_kind_generators.cc:392-433`:

| Параметр | Default | Диапазон |
|---|---:|---:|
| Mode | Edges | 4 режима |
| Contrast | 1.0 | 0…4 |
| Brightness | 0.0 | −1…1 |
| Invert | off | on/off |
| Sharp…Huge | 1.0 каждый | 0…2 |
| Global Blur | 0.0 | 0…1 |
| Global Balance | 0.0 | −1…1 |
| Micro Intensity | 0.0 | 0…1 |
| Micro Radius | 0.005 (UV) | 0…0.1 |
| Micro Scale | 1.0 | 0…10 |

---

## 3. Таблица различий

| Аспект | TextureCraft | Наша реализация | Что это меняет визуально |
|---|---|---|---|
| Базовая карта (default) | Ray-based Mesh: 4 кольца, wall/spread/true curvature, auto-tonemap по тайлу (`curvature.rs:8-20, 176-200`; `normalization.rs:67-75`) | Pointiness по умолчанию (`DNA_material_types.h:2614`), Normal Filter — опция | Входной сигнал уже разный: у нас более гладкие, «вершинные» края; у TextureCraft острые wall-линии |
| Уровни: радиусы | `[1,2,4,8,16,32,64,128]` texels at 2K, масштабируются от ширины блока (`curvature_sizes.rs:13-14, 92-93`) | L1…L7 = `atlas>>k`, фиксированные 2× downsample, без масштаба от 2K (`mesh_maps_curvature_levels.cc:138-141`) | На 4K наши полосы «мельче» в физическом масштабе; на 1K — крупнее |
| Уровни: фильтр | 3 box pass’а на радиус, отдельно по блокам (`curvature_sizes.rs:101-107, 197-236`) | Один area-average box, напрямую из атласа (`:185-238, 301-336`) | У нас другой frequency response: box ringing/aliasing, особенно на L1/L2 |
| Уровни: хранение | int16 deviation, coarsen step = radius/2 pow2, делящий блок (`curvature_sizes.rs:94-99, 238-253`) | 8-bit RGBA, полный downsample без step (`:269-297`) | У нас бандинг и потеря слабых широких отклонений; память меньше |
| Уровни: padding/UV | nearest-padding по coverage, блюр с нормировкой края блока (`curvature_sizes.rs:75-78, 197-236`) | Coverage не учитывается; читается весь тайл, margin/фон как есть (`:185-238`) | У нас край UV-острова темнеет/плывёт при росте blur; у TextureCraft сохраняет силу |
| UDIM / форма | Прямоугольные блоки, per-tile scale, clamp интерполяции внутри блока (`curvature_sizes.rs:47-49, 75`; `curvature_size_level.rs:16-36`) | Только квадратный атлас и одинаковые тайлы, иначе все полосы → L0 (`mesh_maps_curvature_levels.cc:56-91`) | На UDIM/неквадратном атласе наши слайдеры могут «не работать» |
| Формула весов | `response_r = blur_r(c−0.5)·2√2·r`; веса 0…1, абсолютная сила (`eval.rs:4049-4055`; `composite_curvature_detail.wgsl:9-21`) | `L7 + Σ w_k(L_k−L_{k+1})`; веса 0…2, telescope (`paint_layers_kind.hh:814-829`) | Наши Large/Big/Huge дают контур/ореол, а не заливку широкой формы; при w=1 лестница = L0 |
| Accumulation | Screen/union: `1−Π(1−w·positive)` отдельно для edges и cavities (`composite_curvature_detail.wgsl:20-24`) | Один скаляр, затем `max/abs` (`paint_layers_kind.hh:737-750`) | У нас масштабы гасят друг друга; Dual = abs(net), у TextureCraft Dual = union |
| Mode | Edges/Cavities/Both/Raw, где Raw = `0.5+0.5(e−c)` (`composite_curvature_detail.wgsl:25-30`) | Edges/Cavities/Dual/Unprocessed, где Unprocessed = исходная `c` (`paint_layers_kind.hh:737-750`) | «Dual» и «Raw/Unprocessed» — разные величины |
| Micro: порядок | До построения уровней, в сырую curvature (`generator_maps.rs:33-40`; `generator_p2_micro.wgsl:338-348`) | После полос, до Mode (`paint_layers_generate_build_generator.cc:1220-1379`) | У нас micro не многомасштабный и не участвует в полосах |
| Micro: входы | Height и/или Normal, Sobel/Standard/Smooth, fitted gains (`micro_detail/mod.rs:124-182`) | Только World Normal, 4 tap’а (`paint_layers_kind.hh:842-852`) | У нас нет физического height-divergence и «Smooth» |
| Global Blur | Пост-блюр финальной маски, radius 0…72 px at 2K, 3 box pass (`generator_global.rs:15-18`; `eval.rs:2111`) | Сдвиг индекса лестницы `blur·7` до Mode (`paint_layers_kind.hh:819-826`) | У нас blur «прыгает» по октавам и гасит амплитуду края до Mode |
| Global Balance | Range-remap `GeneratorGlobal::apply` (`generator_global.rs:36-51`) | `clamp(value + balance)` (`paint_layers_kind.hh:831-835`) | У нас balance клипует, у TextureCraft растягивает диапазон |
| Ramp | `level`/`softness` smoothstep, default 0.5/0.5 (`layer.rs:1335-1342`) | Contrast/Brightness/Invert, без level/softness (`paint_layers_kind.hh:721-729`) | У нас другая базовая кривая отклика |
| CPU/GPU | Два независимых builder’а (Rust CPU и WGSL GPU), один алгоритм (`curvature_sizes.rs` vs `curvature_sizes.wgsl`) | Один builder в BKE, оба пути читают одни изображения (`mesh_maps_curvature_levels.cc:365-405`) | У нас проще паритет, но качество builder’а ниже |
| Память | int16 уровни + LRU 256 MB (`curvature_sizes.rs:28-32`) | 8-bit Blender-изображения, владеет материал, без byte-budget (`curvature_levels.cc:269-297`) | У нас меньше памяти, но хуже точность; на UDIM — eager-построение всех тайлов |

---

## 4. Почему пользователь видит другое поведение

### 4.1. При дефолтных весах наша лестница — тождество

При `w_k = 1`:

```text
value = L(7+shift) + Σ_{k=0..6} (L(k+shift) − L(k+1+shift))
      = L(0+shift)
```

При `blur = 0` это ровно `L0` (атлас). То есть **все семь слайдеров по умолчанию не влияют на результат**: они являются коэффициентами разложения, сумма которых сокращается. Пользователь двигает, например, «Large», и видит не «усиление крупных деталей», а **дельту** `(w−1)(L4−L5)` — узкую биполярную полосу вокруг краёв. Это главный источник ощущения «слайдеры работают не так».

У TextureCraft веса не сокращаются: каждый `w_i` умножает **свой** отклик, и при `w_i = 0` этот масштаб исчезает, при `w_i = 1` — присутствует полностью. Сумма весов не обязана быть 1.

### 4.2. Математика: почему Large/Big/Huge у нас «рисуют контур», а не заливают форму

Рассмотрим 1D-профиль широкой выпуклой формы (плато) с отклонением `A` от нейтрали. Пусть `B_r` — box-блюр радиуса `r`.

- TextureCraft: `response_r = 2√2·r·B_r(c−0.5)`. Внутри широкого плато `B_r(c−0.5) ≈ A`, поэтому `response_r ≈ 2√2·r·A`. При `r = 32` gain ≈ 90.5, и даже `A = 0.02` даёт `response ≈ 1.8`, то есть после clamp — полный белый. **Широкий слайдер заливает всю форму.**
- У нас: `band_k = B_{r_k}(c−0.5) − B_{r_{k+1}}(c−0.5)`. Внутри плато, где обе блюр-версии уже равны `A`, `band_k ≈ 0`. Разность ненулевая только **на границе плато**, где один блюр ещё не «догнал» другой. Поэтому `w_k` усиливает **контур/ореол**, а не внутренность. **Широкий слайдер почти не меняет заливку, зато создаёт светлый/тёмный контур.**

Это не «у нас проще» — это разные базисы: у TextureCraft **scale-space response**, у нас **Laplacian/telescoping pyramid**. Для edge-wear они оба могут работать, но для «сделать крупные вмятины видимыми» — по-разному.

### 4.3. Поведение при обнулении весов

- TextureCraft: все `w = 0`, micro = 0 → `edges = 0`, `cavities = 0`. В режиме Edges маска **чёрная**; в Raw — `0.5`.
- У нас: все `w = 0` → `value = L7` — **самый гладкий уровень**, то есть маска показывает широкую curvature, а не чёрный.

Поэтому «выкрутить всё в ноль» даёт противоположные результаты. Это часто воспринимается как «настройки не те».

### 4.4. Global Blur: октавный сдвиг vs линейный радиус, и место в цепочке

Наш `shift = blur·7` — это сдвиг **индекса уровня**, а уровни — октавы. Поэтому:

- при `blur ≈ 0.14` уже происходит переход `L0 → L1` (2× downsample); малые движения в начале дают большой скачок;
- в середине `blur = 0.5` — это `L3/L4` (радиус 8–16 texels at 2K), а не 36 px, как у TextureCraft `0.5·72`;
- в конце `blur = 1` — `L7` (радиус 64 texels at 2K), у TextureCraft — 72 px; на 4K у нас эквивалент 32 px, у TextureCraft — 72 px;
- сдвиг применяется **до** Mode/contrast, поэтому блюр сначала уменьшает амплитуду узкого края, а потом `max((c−0.5)·2, 0)` может «съесть» его в ноль. У TextureCraft блюр идёт **после** собранной маски: край расширяется и мягко гаснет, сохраняя форму.

Отсюда: у нас рост Global Blur часто выглядит как «края исчезают», а не «края размываются».

### 4.5. Accumulation и Mode: почему Dual/Raw ведут себя иначе

У TextureCraft edges и cavities — **два независимых union-аккумулятора**. Если в текселе есть и выпуклость, и вогнутость разных масштабов, обе могут быть белыми; `Both` = union, `Raw` = `0.5+0.5(e−c)`.

У нас один скаляр `c`, и:

- `Dual = abs(c−0.5)·2` — выпуклость и вогнутость **взаимно гасятся** в скаляре;
- `Unprocessed = c` — это исходная кривизна, а не `0.5+0.5(e−c)`.

Поэтому переключение Edges → Dual → Unprocessed у нас не совпадает с TextureCraft/SP: теряются одновременные edge+cavity детали, а «Raw» показывает не то, что ожидает пользователь.

### 4.6. Micro: другой вход, другой порядок, другой масштаб

У нас micro:
- только normal;
- четыре tap’а на одном UV-радиусе;
- добавляется **после** полос;
- lerp к 0.5, а не signed term.

Следствия:
- micro не проходит через лестницу, поэтому не даёт «острого на всех масштабах» и не блюрится вместе с curvature;
- нет height-divergence, поэтому нет физических острых царапин/пор;
- при `micro_intensity` слайдер плавно тянет всю маску к нейтрали 0.5, а у TextureCraft intensity усиливает добавку, не убивая базовую curvature.

### 4.7. Resolution dependence

Наши уровни — `atlas>>k`, то есть **фиксированные 2× downsample** независимо от разрешения. На 4K L7 — это 128 texels = 32 px в 2K-эквиваленте; у TextureCraft радиус масштабируется от ширины блока: radius 64 на 4K даёт `64·4096/2048 = 128` texels = 64 px в 2K-эквиваленте. Поэтому на 4K наши «Huge» и Global Blur заметно слабее/мельче, чем у TextureCraft; на 1K — наоборот, крупнее. Пользователь, меняя resolution, видит несогласованное поведение.

### 4.8. UV-края и padding

TextureCraft перед блюром делает nearest-padding по coverage и делит на долю окна внутри блока, поэтому край UV-острова сохраняет значение, а не сосёт фон. У нас builder читает весь тайл: если в атласе есть пустые/фоновые texel’ы или чужой margin, box-average подмешивает их. При росте blur/широких весов край острова темнеет или «съедается». На маленьких тайлах и UDIM это особенно заметно.

### 4.9. Базовая карта

Если пользователь сравнивает на дефолтном бейке, то у нас это **Pointiness**, а у TextureCraft — **ray Mesh**. Pointiness:
- сглаживает края по вершинам/граням;
- не даёт узких wall-линий;
- по-разному ведёт себя на низкополигональной и высокополигональной геометрии.

Даже если генератор сделать идеально, входной сигнал будет другим. Это может быть **главной** причиной, если сравнение идёт «из коробки».

### 4.10. 8-битные уровни и один box pass

Наши L1/L2 — half/quarter-res 8-bit, а TextureCraft для radius 1 и 2 хранит full-res int16. Поэтому:
- наши «Sharp/Fine» теряют тонкие линии и могут алиасить;
- 8-bit квантует слабые широкие отклонения (шаг 1/255), что даёт бандинг на градиентах;
- один box pass даёт sinc-боковые лепестки, а 3 box pass — более гауссову форму; отсюда разные ореолы при одинаковых весах.

---

## 5. Что нужно изменить, чтобы дойти до поведения SP/TextureCraft

### 5.1. Структура данных уровней

Предлагаю заменить текущие 7 «mip-изображений» на структуру, близкую к TextureCraft:

```cpp
struct CurvatureLevel {
  uint32_t radius;      // texels at 2K: 1,2,4,8,16,32,64[,128]
  uint32_t step;        // coarsen step, pow2, делит block_w и block_h
  uint32_t width, height; // размер в stored texels = ceil(atlas/step)
  uint32_t block_w, block_h; // UV tile block в stored texels
  std::vector<int16_t> deviation; // (c - 0.5) * 65534
  // padding/coverage можно не хранить в уровне, если builder получает coverage
};
```

Ключи кэша: `atlas session_uid + pixel_version + resolution + tile set + block_scales + micro settings hash`. Хранить levels как derived data, не как сохраняемое состояние (у нас уже так для изображений, но лучше не писать их в .blend как ID-блоки; текущее поведение — internal-карты, допустимо).

Для 4K/UDIM:
- радиусы считать `radius = round(size_2k * block_w / 2048)`, как TextureCraft;
- `step = max(radius/2, 1).next_power_of_two()`, уменьшать, пока не делит `block_w` и `block_h`;
- строить **только нужные** уровни (по `weights > 0`), а не все 7;
- строить **по тайлу** лениво, а не весь атлас сразу (наш `:326-333` сейчас eager).

### 5.2. Построение уровней (CPU/GPU)

Псевдокод:

```text
build_level(atlas, coverage, block, radius):
    deviation = pad_nearest(atlas - 0.5, coverage, block)   // внутри блока
    for pass in 0..3:                                       // 3 box pass по X
        blur_rows(deviation, radius, block, normalize_edges=true)
    for pass in 0..3:                                       // 3 box pass по Y
        blur_cols(deviation, radius, block, normalize_edges=true)
    level = coarsen(deviation, step, block, quantize=int16)
```

- `pad_nearest`: для каждого непокрытого texel’а — ближайший покрытый **внутри того же UV-блока**; если блок пуст — deviation = 0.
- `blur_rows/cols`: читать только внутри блока, делить на долю окна внутри блока (как `window_inside`/`inside_weights`).
- `coarsen`: среднее по `step×step`, `round(mean·65534)`, clamp int16.
- Для GPU — те же compute pass’ы, что `curvature_sizes.wgsl`: `pad_curvature`, `blur_curvature`, `coarsen_curvature`, `plan_atlas`.
- Для малых радиусов (1, 2) хранить **full-res**, не decimate: иначе Sharp/Fine теряют смысл.

### 5.3. Новая CPU-формула

```text
// c0 = atlas red (0..1); levels[i] = deviation of radius r_i
edges = 0; cavities = 0
for i in 0..7:
    w = clamp(weight[i], 0, 1)
    if i == 0:
        response = (c0 - 0.5) * 2.0
    else:
        response = level[i-1] * (2.0 * sqrt(2.0) * SIZES[i])

    edges    = 1 - (1 - edges)    * (1 - w * clamp( response, 0, 1))
    cavities = 1 - (1 - cavities) * (1 - w * clamp(-response, 0, 1))

edges    = 1 - (1 - edges)    * (1 - max(micro, 0))
cavities = 1 - (1 - cavities) * (1 + min(micro, 0))

switch mode:
  Edges:        edges
  Cavities:     cavities
  Both:         1 - (1 - edges) * (1 - cavities)
  Raw:          0.5 + 0.5 * (edges - cavities)
```

Это буквально `composite_curvature_detail.wgsl:1-30` и `eval.rs:4029-4058`, но с нашими именами. Если хочется сохранить наши 7 слайдеров, отобразить их на `SIZES = [0,1,2,4,8,16,32]` (7 значений), а радиус 64/128 оставить для wear/будущего.

### 5.4. Новая GPU-формула

```wgsl
fn generator_curvature(effect, pixel, finest, mode, micro) -> f32 {
  var edges = 0.0;
  var cavities = 0.0;

  for (var i = 0u; i < 7u; i++) {
    let w = clamp(weight[i], 0.0, 1.0);
    if (w == 0.0) { continue; }

    var response: f32;
    if (i == 0u) {
      response = (finest - 0.5) * 2.0;
    } else {
      let size = f32(1u << (i - 1u)); // 1,2,4,8,16,32
      response = generator_level_at(effect, bake_pixel, i - 1u) * (2.8284271247461903 * size);
    }

    edges    = 1.0 - (1.0 - edges)    * (1.0 - w * clamp( response, 0.0, 1.0));
    cavities = 1.0 - (1.0 - cavities) * (1.0 - w * clamp(-response, 0.0, 1.0));
  }

  edges    = 1.0 - (1.0 - edges)    * (1.0 - max(micro, 0.0));
  cavities = 1.0 - (1.0 - cavities) * (1.0 + min(micro, 0.0));

  switch mode { ... }
}
```

Наши текущие узлы `generator_curvature_bands_ensure` можно оставить только для legacy-модели; для новой модели узлов будет **меньше** (нет 15 tent-узлов и 8 shifted), но добавятся 6 чтений уровней — это дешевле, чем текущие ~700 Math-узлов.

### 5.5. Куда девать Global Blur / Balance

**Global Blur** лучше сделать настоящим пост-эффектом поверх финальной маски:

```text
mask0 = mode(edges, cavities, micro)
mask1 = 3_box_blur(mask0, radius = blur * 72 * tile_size/2048)
mask2 = balance/contrast(mask1)
mask3 = invert(mask2)
out   = clamp(mask3 + offset, 0, 1)
```

- Это соответствует `TextureCraft eval.rs:2111` и `GeneratorGlobal`.
- В графе это отдельный stage/blur-узел после генератора, а не сдвиг лестницы.
- Плюс: слайдер становится линейным по радиусу, край расширяется/гаснет, а не исчезает.
- Минус: пост-блюр стоит ещё один проход по маске; для 4K/UDIM это приемлемо, если делать его на рабочем разрешении и с coverage-нормировкой.

**Global Balance** заменить на range-remap:

```text
// balance ∈ -1..1 -> balance01 = 0.5 + 0.5*balance
low  = max(1 - 2*balance01, 0)
high = min(2 - 2*balance01, 1)
value = clamp((value - low) / (high - low), 0, 1)
```

Можно оставить наш `brightness` как отдельный clamped-add, но не смешивать его с Global Balance.

Если хочется сохранить старую лестницу как «быстрый blur», можно оставить её как отдельный режим `Global Blur Mode = Octave` vs `Post`; но для SP-паритета default должен быть `Post`.

### 5.6. Micro

Добавить height-путь и перенести добавление **до** построения уровней:

1. В spec уже есть вторичный атлас; для Curvature сейчас это `MA_MESH_MAP_NORMAL_WORLD` (`paint_layers_generator.cc:60`). Нужен ещё height-слот (или разрешить `Source` height).
2. Считать `term` по формуле TextureCraft:
   - height → Sobel → наклон → tilted normal → divergence;
   - normal → divergence;
   - `Smooth` — height минус блюры на сигмах `[1,2,4,8,16,32,64]`;
   - `term = offset + curvature_intensity·(height_gain·detail_height + normal_gain·detail_normal)`.
3. Добавить `term` к curvature **до** `CurvatureSizes::build` / GPU `curvature_sizes`; тогда micro автоматически многомасштабный.
4. Кэшировать `MicroCurvature` по `(base curvature, height slot key, normal slot key, type, intensities, resolution)` — как TextureCraft `MicroCurvature::of` (`micro_curvature.rs:23-40`).
5. Для интерактивности: при изменении `micro_intensity` пересобирать только micro-карту и уровни; если это дорого, временно оставить наш пост-lerp как fallback, но пометить как `model=1`.

Если height-путь слишком большой для первого этапа, хотя бы:
- перенести normal-micro **до** полос;
- добавить signed term с gain вместо lerp к 0.5;
- сделать несколько радиусов/типов.

### 5.7. Базовый бейк

Для настоящего SP-паритета нужен ray-based Mesh curvature, как `curvature.rs`:

- 4 кольца, wall/spread/true curvature;
- auto-tonemap по тайлу;
- опционально NormalMap-метод с `tanh` и seam-обработкой.

Если это слишком дорого, минимально:
- переключить default на `NORMAL_FILTER` (он ближе к SP, чем Pointiness);
- добавить в Normal Filter авто-нормировку/`tanh`, как `normal_curvature.rs:54-66`;
- увеличить/настроить радиус и scale.

### 5.8. Что можно сохранить

Можно и нужно сохранить:

- слоты `MaterialMeshMapSlot`, `BKE_mesh_maps_curvature_level_image`, жизненный цикл `ensure/valid/clear/purge` — они корректны;
- кэш-ключи `session_uid + pixel_version`;
- UI-имена Sharp…Huge, группировку, enum-параметры, IDProperty-хранение;
- CPU/GPU parity-тесты и инфраструктуру `paint_layers_graph_eval_generator_test`, `paint_layers_composite_mesh_map_test`;
- текущие 7 уровней как **хранилище** (но переписать builder и формат);
- margin/dilate бейка — он помогает, но уровни всё равно должны знать coverage.

Переписать:

- `mesh_maps_curvature_levels.cc` — builder (padding, 3 box pass, int16, step, per-tile lazy, rectangular);
- `paint_layers_kind.hh` — формулы полос, mode, micro, balance;
- `paint_layers_generate_build_generator.cc` — граф под новую формулу (меньше узлов);
- `paint_material_composite_generator.cc` — CPU-фактор;
- defaults в `paint_layers_kind_generators.cc`;
- base bake default/method.

### 5.9. Миграция параметров и дефолтов

Проблема: у нас уже есть параметры `sharp…huge`, `global_blur`, `global_balance`, `micro_*`, и старые файлы хранят их по именам. Нельзя отличить «старые дефолты all-ones» от «пользователь сознательно поставил all-ones».

Рекомендация:

1. Добавить `curvature_model` (int, default 2 для новых строк, 1 для старых файлов, если параметра нет).
2. `model=1` — текущая telescope-формула и текущие дефолты; `model=2` — новая per-radius union-формула.
3. В `model=2` дефолты: weights `[1, .85, .7, .55, .4, .25, .15]`, mode Edges, global blur 0, global balance 0 (нейтраль в нашей −1…1 шкале), micro off.
4. `global_balance` для `model=2` интерпретировать как `balance01 = 0.5 + 0.5*value` и делать range-remap; для `model=1` оставить clamped-add.
5. При первом открытии старого файла можно показать одноразовое предупреждение «Curvature обновлён; вид изменится» или оставить `model=1` по умолчанию для старых сцен, а новые строки создавать с `model=2`.
6. Если решите не хранить `model`, придётся принять разовый визуальный сдвиг у всех старых файлов; это хуже.

### 5.10. Производительность и память для 4K/UDIM

Оценки:

- Базовая карта 2K f32: ~16 MB/тайл; 4K: ~67 MB/тайл.
- TextureCraft-подобные int16-уровни: сумма площадей при step ≈ `1 + 1 + 1/4 + 1/16 + … ≈ 2.31` от базовой площади, по 2 байта → ~4.6 байт/texel. Для 4K это ~77 MB/тайл только уровни; 10 UDIM → ~770 MB. Поэтому нужен LRU (256 MB, как у TextureCraft) и ленивое построение по тайлам.
- Наши текущие 8-bit уровни: сумма площадей ≈ 0.333, по 4 байта (RGBA8) → ~1.33 байт/texel; 4K ~22 MB/тайл. Легче, но качество хуже. Компромисс: int16 для radius 1–8, 8-bit для 16–128; либо int16 только для low levels.
- Строить уровни на GPU (compute) или через `threading::parallel_for`, а не синхронно на главном потоке; текущий `ensure` делает 7 уровней × все тайлы последовательно (`:382-396`) — на 4K/UDIM это заметный hitch.
- Не строить уровни, которые не нужны: `blurred_sizes_in_use`/`needed` уже есть в TextureCraft; у нас все 7 всегда.
- Для пост-блюра маски использовать рабочее разрешение и coverage-нормировку; не гонять full 8K, если preview 2K.

---

## 6. План проверки

### 6.1. Unit-тесты математики

1. **Level radii/step**: для block 2048/4096 и каждого радиуса проверить `radius`, `step`, `width/height`, что `step` делит block.
2. **Padding**: синтетический атлас с островом; на границе острова значение уровня равно внутреннему (не тянет фон); ср. `curvature_sizes.rs` тесты `padding_keeps_an_island_border_from_reading_flat` (`:386-400`).
3. **No cross-tile bleed**: два UV-блока с разными значениями; все уровни на границе сохраняют значения своего блока (ср. `coarse_sizes_do_not_blend_between_uv_tiles`, `:262-276`).
4. **Blur normalization**: однородное поле сохраняет значение на краю блока (ср. `uniform_curvature_keeps_its_strength_at_block_borders`, `:402-420`).
5. **Quantization**: int16 ошибка ≤ 1/65534; 8-bit ошибка ≤ 1/255 (для сравнения).
6. **Formula invariants**:
   - `w=0` все → edges=0, cavities=0 (TextureCraft-семантика);
   - `w` только один → отклик только этого радиуса;
   - `Both >= max(Edges, Cavities)`;
   - `Raw = 0.5 + 0.5(e−c)`;
   - при `micro=0` micro-ветка не меняет результат.
7. **Legacy model=1**: старые all-ones дают ровно `L0`; проверка обратной совместимости.

### 6.2. CPU/GPU parity

- Один и тот же synthetic input, 4 mode × 7 weights × blur {0, .25, .5, 1} × balance {−1, 0, 1} × micro {0, .5, 1}.
- Сравнение с допуском: f32 CPU vs GPU — `1e-5`; int16-уровни — `2/65534`.
- Отдельно UDIM: UV в тайле 1001 и 1002, разные размеры/scale, missing normal tile.
- Отдельно отсутствующий уровень: fallback на L0/нейтраль должен совпадать.

### 6.3. Golden/visual тесты

Синтетические сцены/паттерны:

- одиночный step edge (1 px, 4 px, 32 px);
- тонкая линия (1 px) на плоскость;
- широкая выпуклая плато/валик;
- куб с фаской, сфера, тор, цилиндр;
- UV-шов и две UV-острова рядом;
- UDIM 2 тайла с разными размерами;
- flat 1×1 (нейтраль);
- height/normal micro: царапины, поры, волны.

Для каждого — эталонные PNG для:
- 4 Mode;
- 7 весов по отдельности (0, 0.5, 1) и all-default;
- Global Blur 0, .25, .5, .75, 1;
- Global Balance −1, 0, 1;
- Micro 0, .5, 1.

Метрики:
- SSIM/perceptual diff против эталонов SP (снять в SP при тех же 2K/UDIM и тех же настройках);
- ширина края (FWHM) vs радиус — должна быть монотонной и линейной;
- «ореол»: min/max вдоль профиля, амплитуда отрицательного лепестка — не должно быть сильного ringing;
- banding: число уровней на градиенте (8-bit vs int16);
- изотропия: поворот паттерна на 90°/45°.

### 6.4. Регрессии

- Старые файлы `model=1` — байт-в-байт/в допуске совпадают с текущим HEAD.
- `model=2` default — не равен `L0`; веса работают как absolute response.
- UDIM/неквадратный атлас: либо корректные уровни, либо явное сообщение/флаг, а не молчаливый L0.
- Перебейк/смена resolution/pixel_version инвалидирует уровни и кэш micro.
- Память: 2K/4K один тайл, 10 UDIM; замерить peak и время построения.

### 6.5. Визуальный контроль «как SP»

Минимальный набор, который ловит большинство расхождений:

1. Куб с фаской 2 мм, 2K, default: сравнить Edge/Cavities/Dual/Raw.
2. Панель с широкой вмятиной и острыми краями: проверить, что Large/Huge заливают вмятину, а не только контур.
3. Тонкая царапина: проверить Sharp/Fine и micro.
4. UV-шов: проверить отсутствие тёмной линии при blur.
5. UDIM 2 тайла: проверить, что слайдеры работают на обоих.
6. 4K vs 2K: один и тот же паттерн должен выглядеть одинаково по физическому масштабу.

---

## 7. Открытые вопросы и риски

1. **Почему именно `2√2`** — не выведено из кода; это fitted-константа. Нужна калибровка на эталоне SP; возможно, для наших уровней понадобится другой gain.
2. **Точные дефолты SP** для весов и Global Blur/Balance. `BROAD_WEIGHTS` в TextureCraft — «tuned by eye» (`curvature_detail.rs:17`), а не официальная формула SP. Стоит снять эталоны из SP.
3. **Порядок Global Blur относительно Mode/ramp в SP.** TextureCraft делает post-ramp; design doc §5.1 говорит, что SP делает blur после всех эффектов. Нужна проверка на реальном SP.
4. **Pointiness vs ray**: неясно, какой метод пользователь реально использует в сравниваемых файлах. Если Pointiness — расхождение может доминировать над генератором.
5. **Coverage/padding нашего атласа**: насколько margin/dilate заполняет фон и можно ли на него опереться без отдельного coverage. Нужно проверить на реальном бейке 2K/4K/UDIM.
6. **Не-квадратные атласы/UDIM разных размеров**: поддерживать per-axis и per-tile scale — это заметная работа; без неё часть сцен будет молча деградировать.
7. **Micro height**: семантика `Source` height, единицы, калибровка `height_intensity`, `Smooth` sigmas. Без запуска и эталонов нельзя точно подобрать.
8. **Производительность пост-блюра** на 4K/UDIM в графе: возможно, придётся делать отдельный compute-pass, а не узлы; это архитектурное решение.
9. **GPU-точность/квантование**: int16-уровни и f32 interpolation; на разных адаптерах возможны 1–2 LSB; допуски тестов надо задать.
10. **Совместимость старых файлов**: без `model`-флага неизбежен визуальный сдвиг; с флагом — две ветки формулы и больше тестов.

---

## Приложение: карта ключевых файлов

### TextureCraft

- `crates/core/src/layer/curvature_detail.rs:13-34` — SIZES, BROAD/EDGE weights, defaults.
- `crates/core/src/layer/curvature_mode.rs:5-18` — режимы.
- `crates/core/src/layer/micro_details.rs:60-124` — defaults/диапазоны micro.
- `crates/core/src/layer/generator_global.rs:3-55` — Global Blur/Balance/Contrast.
- `crates/core/src/layer.rs:1335-1382` — level/softness/shape.
- `crates/compose/src/curvature_sizes.rs:13-14, 74-111, 197-253` — построение уровней.
- `crates/compose/src/curvature_size_level.rs:1-36` — формат/сэмплирование.
- `crates/compose/src/micro_detail/mod.rs:30-33, 124-182` — micro formulas.
- `crates/compose/src/micro_detail/micro_curvature.rs:23-40` — micro → curvature → levels.
- `crates/compose/src/generator_maps.rs:33-40` — levels from micro-adjusted curvature.
- `crates/compose/src/eval.rs:685-688, 2080-2123, 2202-2206, 4029-4058` — gain, global blur, finish, bands.
- `crates/render/src/shaders/composite_curvature_detail.wgsl:1-30` — сборка edges/cavities/mode.
- `crates/render/src/shaders/curvature_sizes.wgsl:174-268` — GPU уровни.
- `crates/render/src/gpu_curvature.rs:34-95` — plan_atlas/level_step.
- `crates/bake/src/map/curvature.rs:8-20, 92-200` — ray Mesh.
- `crates/bake/src/map/normal_curvature.rs:54-67` — NormalMap.
- `crates/bake/src/map/normalization.rs:67-75` — auto-tonemap.

### Наш код

- `source/blender/blenkernel/intern/paint_layers/paint_layers_kind.hh:721-835, 842-852` — формулы.
- `source/blender/blenkernel/intern/paint_layers/paint_layers_kind_generators.cc:392-433` — defaults.
- `source/blender/blenkernel/intern/paint_layers/paint_layers_generate_build_generator.cc:1025-1163, 1192-1212, 1220-1424` — граф.
- `source/blender/blenkernel/intern/paint_material_composite_generator.cc:377-456` — CPU-фактор.
- `source/blender/blenkernel/intern/mesh_maps/mesh_maps_curvature_levels.cc:51-141, 185-238, 269-336, 365-405` — уровни.
- `source/blender/blenkernel/intern/mesh_maps/mesh_maps_bake.cc:369-384, 1620-1724` — base bake.
- `source/blender/makesdna/DNA_material_types.h:1625, 2614` — default method.
- `source/blender/blenkernel/BKE_paint_layers.hh:4678, 4686` — 7 levels / micro blur growth.
- `docs/superpowers/specs/2026-12-01-curvature-generator-multiscale-design.md` — принятый дизайн.
