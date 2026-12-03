# Curvature multiscale + Micro Details Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Дать генератору Curvature пирамиду блюра атласа (7 полос Sharp…Huge), Global Blur, Global Balance и Micro Details из World Space Normals — с мгновенной реакцией слайдеров и паритетом CPU/GPU.

**Architecture:** После бейка из curvature-атласа строится лестница `L0..L7`: `L0` — сам атлас, `L1..L7` — 8-битные внутренние изображения с половинным разрешением. Граф и CPU-композит читают одни и те же уровни, считают семь полос (`L_k − L_{k+1}`), сдвигают лестницу на `global_blur`, домешивают Micro Details из вторичного атласа World Space Normals, затем Mode, локальные Contrast/Brightness/Invert и Global Balance. Всё, кроме Micro-ветки, — value-параметры (uniform-ы), поэтому слайдеры не перестраивают граф.

**Tech Stack:** C++ (Blender bke/editors, DNA/RNA), сгенерированные шейдерные node-группы, GoogleTest, Python UI (без правок).

**Spec:** `docs/superpowers/specs/2026-12-01-curvature-generator-multiscale-design.md`

## Global Constraints

- НЕ выполнять сборку проекта и НЕ запускать тесты командами сборки — пользователь собирает вручную. В шагах «проверка» указана команда, которую исполнитель обязан записать в отчёт, но не запускать.
- НЕ выполнять никакие git-операции: `git add`, `git reset`, `git restore`, `git stash`, `git checkout`, `git commit`, `git rm` запрещены. Индекс не трогать.
- Новые параметры схемы хранятся по имени (`row.system_properties`); миграция файлов не нужна. Дефолты обязаны воспроизводить текущее поведение.
- Уровни — 8-битные Non-Color изображения с флагом `IMA_PAINT_LAYER_INTERNAL_MAP`.
- Формулы CPU и GPU обязаны совпадать; паритет проверяется тестами, допуск `1e-5f` (как в существующих curvature-тестах).
- Не менять несвязанные файлы; комментарии в коде — по-английски, в стиле окружающего кода.
- Ответы пользователю — по-русски.

## Review Focus

1. Старый .blend без уровней: дефолты дают ровно прежний результат, ничего не падает (Task 6, Task 8).
2. UDIM-атлас из нескольких тайлов: уровни повторяют набор тайлов, выборка идёт по тому же UV (Task 3).
3. Перебейк/подмена атласа, смена разрешения: уровни инвалидируются и строятся заново, граф перестраивается один раз (Task 3, Task 4).
4. Micro Details при пустом слоте World Space Normals: фактор не меняется, слот показывает «Bake needed», крэша нет (Task 5, Task 7).
5. Крайности Global Blur/весов (все 0, все 1, blur 0/1): веса уровней всегда суммируются в 1, маска не темнеет, нет NaN (Task 1, Task 7).

---

### Task 1: Чистая математика curvature (полосы, сдвиг, баланс, нормали)

**Files:**
- Modify: `source/blender/blenkernel/BKE_paint_layers.hh` (публичная константа)
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_kind.hh` (формулы)
- Test: `source/blender/blenkernel/intern/paint_layers/tests/paint_layers_curvature_levels_test.cc` (создать)
- Test build: `source/blender/blenkernel/CMakeLists.txt` (найти блок тестов paint_layers и добавить файл рядом с `paint_layers_graph_eval_generator_test.cc`)

**Interfaces:**
- Consumes: ничего.
- Produces:
  - `inline constexpr int PAINT_LAYERS_CURVATURE_LEVELS_NUM = 7;` в `BKE_paint_layers.hh`.
  - В `paint_layers_kind.hh`:
    - `constexpr int PAINT_LAYER_GEN_CURVATURE_BANDS_NUM = PAINT_LAYERS_CURVATURE_LEVELS_NUM;`
    - `constexpr int PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM = PAINT_LAYERS_CURVATURE_LEVELS_NUM + 1;`
    - `float paint_layer_generator_curvature_level_weight(int level, float index);`
    - `float paint_layer_generator_curvature_shifted_level(const float levels[PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM], float index);`
    - `float paint_layer_generator_curvature_bands(const float levels[PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM], const float bands[PAINT_LAYER_GEN_CURVATURE_BANDS_NUM], float blur);`
    - `inline float paint_layer_generator_curvature_balance(float value, float balance);`
    - `float paint_layer_generator_curvature_from_normals(const float right[3], const float left[3], const float up[3], const float down[3], float scale);`

**Поведение (зафиксировано):**
- `level_weight(level, index)` = `max(0, 1 - |level - index|)` для `level < 7`; для `level == 7` к нему добавляются веса «виртуальных» уровней 8..14 (`sum_{j=8..14} max(0, 1 - |j - index|)`), чтобы сумма весов по уровням всегда была 1 и блюр насыщался на `L7`.
- `shifted_level(levels, index) = sum_{j=0..7} level_weight(j, index) * levels[j]`.
- `bands(levels, bands, blur)`: `shift = blur * 7`; `out = shifted_level(levels, 7 + shift)`; для `k = 0..6` `out += bands[k] * (shifted_level(levels, k + shift) - shifted_level(levels, k + 1 + shift))`.
- `balance(value, balance) = clamp(value + balance, 0, 1)`.
- `from_normals(...)`: декодировать `rgb*2-1` у четырёх сэмплов; `du = (right.x - left.x)`, `dv = (up.y - down.y)`; `value = 0.5 + 0.5 * clamp((du + dv) * scale, -1, 1)`.

- [ ] **Step 1: Написать падающий тест на тождество и сумму весов**

```cpp
TEST(PaintLayersCurvatureLevelsTest, unit_bands_read_the_atlas)
{
  const float levels[8] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f};
  const float bands[7] = {1, 1, 1, 1, 1, 1, 1};
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_bands(levels, bands, 0.0f), levels[0]);
}

TEST(PaintLayersCurvatureLevelsTest, weights_always_sum_to_one)
{
  for (const float blur : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
    const float levels[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    const float bands[7] = {0, 0, 0, 0, 0, 0, 0};
    EXPECT_NEAR(paint_layer_generator_curvature_bands(levels, bands, blur), 1.0f, 1e-6f);
  }
}
```

- [ ] **Step 2: Написать остальные тесты**

```cpp
TEST(PaintLayersCurvatureLevelsTest, no_bands_fade_to_the_last_level)
{
  const float levels[8] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f};
  const float bands[7] = {0, 0, 0, 0, 0, 0, 0};
  EXPECT_NEAR(paint_layer_generator_curvature_bands(levels, bands, 1.0f), 0.8f, 1e-6f);
}

TEST(PaintLayersCurvatureLevelsTest, blur_is_monotone_on_a_ramp)
{
  const float levels[8] = {0.0f, 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f};
  const float bands[7] = {1, 1, 1, 1, 1, 1, 1};
  float previous = paint_layer_generator_curvature_bands(levels, bands, 0.0f);
  for (const float blur : {0.25f, 0.5f, 0.75f, 1.0f}) {
    const float value = paint_layer_generator_curvature_bands(levels, bands, blur);
    EXPECT_GE(value, previous - 1e-6f);
    previous = value;
  }
}

TEST(PaintLayersCurvatureLevelsTest, balance_shifts_and_clamps)
{
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_balance(0.2f, 0.5f), 0.7f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_balance(0.9f, 0.5f), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_balance(0.1f, -0.5f), 0.0f);
}

TEST(PaintLayersCurvatureLevelsTest, micro_normals_are_neutral_for_flat_samples)
{
  const float flat[3] = {0.5f, 0.5f, 1.0f};
  EXPECT_NEAR(paint_layer_generator_curvature_from_normals(flat, flat, flat, flat, 1.0f), 0.5f,
              1e-6f);
}
```

- [ ] **Step 3: Реализовать формулы**

В `BKE_paint_layers.hh` добавить константу с комментарием «L1..L7 beside the atlas, L0 is the atlas». В `paint_layers_kind.hh` включить публичный заголовок и реализовать четыре функции рядом с `paint_layer_generator_curvature_apply`. `level_weight` — маленький цикл по `j = level..14`, когда `level == 7`; иначе одно слагаемое.

- [ ] **Step 4: Проверка (не запускать сборку)**

Статически сверить сигнатуры с Interfaces и выполнение `static_assert` (глазами). В отчёт записать команду, которую запустит пользователь: `ninja blender_test -j8` и фильтр `--gtest_filter=PaintLayersCurvatureLevelsTest.*`.

- [ ] **Step 5: Отчёт**

Перечислить изменённые файлы и новые тесты. Git не трогать.

---

### Task 2: Параметры схемы Curvature

**Files:**
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_kind.hh` (enum)
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_kind_generators.cc` (строки схемы + socket-таблица)
- Modify: `source/blender/blenkernel/BKE_paint_layers_generator_registry.hh` (`PAINT_LAYER_GENERATOR_PARAM_MAX`)

**Interfaces:**
- Consumes: `PAINT_LAYER_GEN_CURVATURE_*` из Task 1.
- Produces: индексы `PAINT_LAYER_GEN_CURVATURE_SHARP`, `_FINE`, `_SOFT`, `_MEDIUM`, `_LARGE`, `_BIG`, `_HUGE`, `_GLOBAL_BLUR`, `_GLOBAL_BALANCE`, `_MICRO_INTENSITY`, `_MICRO_RADIUS`, `_MICRO_SCALE`.

**Поведение:**
- Порядок enum: `MODE, CONTRAST, BRIGHTNESS, INVERT, SHARP, FINE, SOFT, MEDIUM, LARGE, BIG, HUGE, GLOBAL_BLUR, GLOBAL_BALANCE, MICRO_INTENSITY, MICRO_RADIUS, MICRO_SCALE, RAMP, PARAM_NUM`; `static_assert(RAMP == PARAM_NUM - 1)`.
- Схема, значения по умолчанию:
  - `sharp`…`huge`: `1.0`, диапазон `0..2`;
  - `global_blur`: `0.0`, `0..1`;
  - `global_balance`: `0.0`, `-1..1`;
  - `micro_intensity`: `0.0`, `0..1`;
  - `micro_radius`: `0.005`, `0..0.1`;
  - `micro_scale`: `1.0`, `0..10`.
- Все 12 новых индексов добавить в `curvature_generator_sockets[]` (имена сокетов — те же подписи), чтобы они стали value-параметрами и получили входы группы.
- Шема Curvature теперь 25 параметров (8 placement + 17). Поднять `PAINT_LAYER_GENERATOR_PARAM_MAX` с 20 до 25 в `BKE_paint_layers_generator_registry.hh` и поправить комментарий (это длина payload-массива `PaintMaterialCompositeGradient::params`).

- [ ] **Step 1: Тест на value-параметры и дефолты**

В `paint_layers_graph_eval_generator_test.cc` (или в тесте схемы, если он есть рядом):

```cpp
TEST_F(PaintLayersGraphEvalTest, curvature_new_params_are_value_inputs)
{
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  for (const int index : {PAINT_LAYER_GEN_CURVATURE_SHARP, PAINT_LAYER_GEN_CURVATURE_HUGE,
                          PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR,
                          PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE,
                          PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY}) {
    EXPECT_TRUE(paint_layer_generator_param_is_value(*row, index));
  }
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_SHARP), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY), 0.0f);
}
```

- [ ] **Step 2: Добавить enum и строки схемы**, затем socket-таблицу (12 строк). Существующие индексы `CONTRAST/BRIGHTNESS/INVERT/RAMP` сохраняют имена; RAMP остаётся последним.
- [ ] **Step 3: Проверка (не запускать)**: сообщить команду теста и результат статической проверки, что `static_assert` выполняется.

---

### Task 3: Ресурс уровней curvature (DNA + построение + жизненный цикл)

**Files:**
- Modify: `source/blender/makesdna/DNA_material_types.h` (`MaterialMeshMapSlot`)
- Modify: `source/blender/blenkernel/BKE_mesh_maps.hh` (API)
- Create: `source/blender/blenkernel/intern/mesh_maps/mesh_maps_curvature_levels.cc`
- Modify: `source/blender/blenkernel/CMakeLists.txt` (новый .cc)
- Modify: `source/blender/blenkernel/intern/mesh_maps/mesh_maps.cc` (инвалидация/копирование/удаление)
- Test: `source/blender/blenkernel/intern/mesh_maps/tests/mesh_maps_curvature_levels_test.cc` (создать) + CMakeLists тестов

**Interfaces:**
- Consumes: `PAINT_LAYERS_CURVATURE_LEVELS_NUM`.
- Produces:
  - DNA: `struct Image *curvature_levels[PAINT_LAYERS_CURVATURE_LEVELS_NUM] = {};` (в DNA — литерал `[7]`, комментарий).
  - `bool BKE_mesh_maps_curvature_levels_ensure(Main &bmain, Material &ma, MaterialMeshMapSlot &slot);`
  - `void BKE_mesh_maps_curvature_levels_clear(MaterialMeshMapSlot &slot);`
  - `Image *BKE_mesh_maps_curvature_level_image(const MaterialMeshMapSlot &slot, int level);` (`0` = `slot.image`).
  - `bool BKE_mesh_maps_curvature_levels_valid(const MaterialMeshMapSlot &slot);`
  - `void BKE_mesh_maps_curvature_levels_ensure_material(Main &bmain, Material &ma);` (перебирает слоты `MA_MESH_MAP_CURVATURE`).

**Поведение:**
- Для `slot.image` с разрешением `S`: уровень `i = 1..7` имеет размер `max(4, S >> i)`. Тайлы повторяют набор тайлов источника; каждый уровень — tiled generated image, 8-бит, Non-Color (`colorspace_settings.name = "Non-Color"`), флаг `IMA_PAINT_LAYER_INTERNAL_MAP`, `alpha_mode = IMA_ALPHA_STRAIGHT`.
- Даунсэмпл: 2×2 box по R источника (float) → `uchar(clamp(round(value * 255)))` в R=G=B, A=255. Для уровня 2+ источник — предыдущий уровень (читается через `BKE_image_acquire_ibuf`).
- Идемпотентность: если все 7 изображений есть и их размеры равны ожидаемым — ничего не делать.
- `clear` освобождает 7 изображений (`id_us_min`, затем `BKE_image_free`-путь, которым пользуются внутренние карты; найти существующий способ в `paint_layers_target.cc`), обнуляет указатели.
- Хуки: `BKE_mesh_maps_slot_image_set_slot` вызывает `clear` перед сменой `slot.image`; `BKE_mesh_maps_slot_remove` и free-путь материала вызывают `clear`; копирование материала шарит уровни (`id_us_plus`) вместе с общим атласом.

- [ ] **Step 1: Тест «половинит и упирается в 4»**

```cpp
TEST(MeshMapsCurvatureLevelsTest, levels_halve_and_floor)
{
  /* build a 64x64 Non-Color generated image, put it in a curvature slot, ensure. */
  EXPECT_EQ(BKE_image_get_size(...level 1...), 32);
  EXPECT_EQ(... level 5 ..., 4);
  EXPECT_EQ(... level 7 ..., 4);
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(slot));
}
```

- [ ] **Step 2: Тесты идемпотентности, инвалидации и формата**

```cpp
TEST(..., levels_are_idempotent) { Image *before = ...level(1); ensure; EXPECT_EQ(level(1), before); }
TEST(..., levels_clear_when_the_atlas_is_replaced) { set a second image; EXPECT_FALSE(valid(slot)); }
TEST(..., levels_are_internal_and_noncolor) { EXPECT_TRUE(flag & IMA_PAINT_LAYER_INTERNAL_MAP); EXPECT_STREQ(colorspace_settings.name, "Non-Color"); }
```

- [ ] **Step 3: Реализовать** DNA-поле, API и новый .cc; подключить инвалидацию в `mesh_maps.cc`; добавить файл в CMake.
- [ ] **Step 4: Проверка (не запускать)**, отчёт.

---

### Task 4: Интеграция уровней в бейк, назначение и regen

**Files:**
- Modify: `source/blender/editors/object/mesh_map/mesh_map_bake.cc` (после коммита curvature-тайла)
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_generator.cc` (`BKE_paint_layers_generator_map_image_set`)
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_generate_regen.cc` (начало regen, до вычисления root hash)
- Test: `source/blender/blenkernel/intern/mesh_maps/tests/mesh_maps_bake_test.cc` (или curvature-тест)

**Interfaces:**
- Consumes: `BKE_mesh_maps_curvature_levels_ensure_material`, `..._ensure`.
- Produces: уровни существуют после бейка, ручного назначения и regen.

**Поведение:**
- Бейк: после записи всех тайлов curvature-пары вызвать `BKE_mesh_maps_curvature_levels_clear(slot)` и `..._ensure(bmain, ma, slot)` один раз на материал (не на тайл).
- `BKE_paint_layers_generator_map_image_set`: после `BKE_mesh_maps_slot_image_set` вызвать `..._ensure(*G_MAIN, ma, *slot)` (уже есть доступ к `G_MAIN`), чтобы ручное назначение сразу давало полосы.
- Regen: в `paint_layers_regen` (функция с `bmain`) вызвать `BKE_mesh_maps_curvature_levels_ensure_material(*bmain, ma)` **до** вычисления `root_hash`, чтобы появление уровней попало в топологический хэш и граф перестроился один раз.
- Тест: после `BKE_mesh_maps_bake_*` для curvature — `BKE_mesh_maps_curvature_levels_valid(*slot)` истинно; после regen в graph-eval фикстуре — тоже.

- [ ] **Step 1: Написать тест** (бейк создаёт уровни; regen создаёт уровни для материала с атласом).
- [ ] **Step 2: Реализовать три вызова**, следуя существующим путям уведомлений/пометок.
- [ ] **Step 3: Проверка (не запускать)**, отчёт.

---

### Task 5: Вторичный атлас World Space Normals

**Files:**
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_generator.cc` (spec-таблица)
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_kind.hh` (`vector_secondary`)
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_composite.cc` (копия вторичного атласа)
- Test: `paint_layers_graph_eval_generator_test.cc` (spectest)

**Interfaces:**
- Consumes: `MeshMapGeneratorSpec`.
- Produces:
  - Строка spec: `{MA_PAINT_LAYER_GENERATOR_CURVATURE, MA_MESH_MAP_CURVATURE, MA_MESH_MAP_NORMAL_WORLD, false, true}` — последнее поле новое: `bool vector_secondary`.
  - `paint_layer_mesh_map_is_scalar`/каналы вторичного атласа учитывают `vector_secondary`.

**Поведение:**
- Вторичный атлас копируется как RGB (3 канала). `paint_layer_generator_mesh_map_atlas_type_secondary(CURVATURE) == MA_MESH_MAP_NORMAL_WORLD`.
- UI вторичного слота появляется сам (общая `draw_generator_mesh_map_slots`); правок Python не требуется.
- Тест: spec-таблица и `paint_layer_mesh_map_is_scalar(MA_MESH_MAP_NORMAL_WORLD) == false`; после бейка/назначения normal atlas CPU-фактор видит 3 канала.

- [ ] **Step 1: Тест spec-таблицы** (`secondary_map == MA_MESH_MAP_NORMAL_WORLD`, vector secondary).
- [ ] **Step 2: Реализовать** поле, spec-строку и каналы копии.
- [ ] **Step 3: Проверка (не запускать)**, отчёт.

---

### Task 6: CPU-композит: уровни, полосы, баланс, микродетали

**Files:**
- Modify: `source/blender/blenkernel/BKE_paint_material_composite.hh` (payload)
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_composite.cc` (describe + key)
- Modify: `source/blender/blenkernel/intern/paint_material_composite_generator.cc` (фактор + hash)
- Modify: `source/blender/blenkernel/intern/paint_material_composite.cc` (геттер копии по Image — если он там)
- Test: `paint_layers_composite_mesh_map_test.cc`

**Interfaces:**
- Consumes: `paint_layer_generator_curvature_bands`, `..._from_normals`, `..._balance`, `PAINT_LAYERS_CURVATURE_LEVELS_NUM`, `BKE_mesh_maps_curvature_level_image`.
- Produces:
  - `PaintMaterialCompositeGradient::mesh_map_levels` — `std::array<PaintMaterialMeshMapAtlasRef, PAINT_LAYERS_CURVATURE_LEVELS_NUM>` (7 элементов; `[0]` = L1 … `[6]` = L7).
  - `PaintMaterialMeshMapAtlasRef BKE_paint_material_mesh_map_atlas_image_get(const Image &image, int16_t type, int tile_number, PaintLayersMeshMapAtlasCache *cache);` (публичный заголовок; `..._atlas_get` вызывает его после резолва слота).

**Поведение фактора:**
1. Собрать `levels[0..7]`: `levels[0]` — из `mesh_map_atlas.atlas` (R), `levels[i]` — из `mesh_map_levels[i-1].atlas` (R). Если копии уровня нет — использовать ближайший доступный (fallback `levels[0]`).
2. `bands[7]` — из параметров `SHARP..HUGE`.
3. `c = paint_layer_generator_curvature_bands(levels, bands, global_blur)`.
4. Если `micro_intensity > 0` и вторичный атлас есть: сэмплировать 4 соседа в `u ± micro_radius`, `v ± micro_radius` (Extend, bilinear, те же функции `mesh_map_atlas_sample`), декодировать и получить `m = from_normals(...)`; `c = lerp(c, m, clamp(micro_intensity,0,1))`.
5. `c = paint_layer_generator_curvature_side(c, mode)`; `c = paint_layer_generator_levels_apply(c, brightness, contrast, invert)`; `return paint_layer_generator_curvature_balance(c, global_balance)`.
6. `composite_generator_hash` сворачивает хэши ключей всех уровней (`mesh_map_levels[i].key.hash()`) и вторичного атласа (уже есть).
7. Обновить все явные copy/move-конструкторы `PaintMaterialCompositeGradient` — новый член должен копироваться/перемещаться.

**Тесты:**
- `curvature_cpu_without_levels_matches_the_old_factor` (golden на атласе).
- `curvature_cpu_bands_identity_with_unit_weights` (уровни есть, веса 1, blur 0 → старый результат).
- `curvature_cpu_balance_expands_the_edges` (balance>0 → min value растёт).
- `curvature_cpu_micro_details_change_the_factor` (нормали варьируются; intensity 0 → без изменений).
- `curvature_cpu_missing_secondary_ignores_micro`.

- [ ] **Step 1: Тесты** (перечислены выше; конкретные значения — из фикстуры `add_curvature_atlas`).
- [ ] **Step 2: Реализовать payload, геттер, фактор, хэш**; прогнать статическую проверку.
- [ ] **Step 3: Отчёт**, сборку не запускать.

---

### Task 7: Граф: уровни, полосы, blur, баланс, Micro Details

**Files:**
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_generate_build_generator.cc`
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_generate_build_intern.hh`
- Modify: `source/blender/blenkernel/intern/paint_layers/paint_layers_generate_topology.cc`
- Test: `paint_layers_graph_eval_generator_test.cc`

**Interfaces:**
- Consumes: `generator_mesh_map_read_ensure` (primary), `BKE_mesh_maps_curvature_level_image`, value-параметры из Task 2, spec из Task 5.
- Produces:
  - `NodeOutput PaintLayersTreeBuilder::generator_curvature_bands_ensure(bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput levels[PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM], Vector<bNode *> &r_nodes_made);` (объявление в `paint_layers_generate_build_intern.hh`).
  - Обновлённый `generator_curvature_factor_ensure`.

**Поведение графа:**
- После чтения первичного атласа (L0) создать Image Texture `Extend` для каждого существующего уровня (`slot->curvature_levels[i]`, читать `BKE_mesh_maps_slot_find(ma, MA_MESH_MAP_CURVATURE)`) и привязать к тому же `placed` выходу; отсутствующий уровень = L0.
- `generator_curvature_bands_ensure` строит ровно формулу `paint_layer_generator_curvature_bands`: tent-веса узлами Math (Abs/Subtract/Maximum/Multiply/Add), сдвиг из входа `GLOBAL_BLUR`, веса из входов `SHARP..HUGE`. Общая логика: 8 shifted levels = Σ weight·level, fold в L7.
- Micro Details: вторичный атлас читается тем же `generator_mesh_map_read_ensure` (secondary) в отдельный Image Texture; 4 сэмпла через Vector Math (`Add`/`Subtract` от `micro_radius`); декод `x*2-1`; `du+dv`; `0.5+0.5*clamp`; `lerp(c, micro, micro_intensity)`.
- Порядок: bands+blur → micro → side(mode) → levels tail (contrast/brightness/invert) → balance. Balance — clamped Add после tail.
- Топологический хэш: добавить в `generator_topology_hash_mix` факт наличия/session uid каждого уровня (как для атласов), чтобы появление уровней перестраивало граф.

**Тесты:**
- `curvature_parity_over_the_bands_and_global_blur` — цикл по весам (`all 1`, `all 0`, одна полоса 2, blur 0.5/1) с `expect_parity(..., 1e-5f)`.
- `curvature_parity_over_the_global_balance` (balance ±0.5).
- `curvature_parity_over_the_micro_details` (интенсивность 0.5, нормали с градиентом).
- `curvature_levels_presence_changes_the_topology_hash`.

- [ ] **Step 1: Тесты паритета и хэша.**
- [ ] **Step 2: Реализовать уровня, bands ensure, micro, balance.**
- [ ] **Step 3: Проверка (не запускать), отчёт.**

---

### Task 8: Полный паритет, обратная совместимость, документация

**Files:**
- Modify: `paint_layers_graph_eval_generator_test.cc` (расширить существующий `curvature_parity_over_the_modes_and_the_levels` новыми параметрами)
- Modify: `docs/superpowers/specs/2026-12-01-curvature-generator-multiscale-design.md` (отметить фактические решения: micro как value-параметры без rebuild; формула весов)
- Test: тот же файл.

**Тесты:**
- `curvature_defaults_match_the_bake` — на атласе без уровней и с уровнями: веса 1, blur 0, balance 0, micro 0 → значение равно `paint_layer_generator_curvature_apply(atlas, mode, brightness, contrast, invert)`.
- Расширить parity-цикл: все 7 весов, blur, balance, micro.
- `curvature_all_band_weights_zero_and_full_blur_lay_the_last_level` (нет NaN, значение == гладкому уровню).

- [ ] **Step 1: Тесты.**
- [ ] **Step 2: Поправить документацию по фактическим решениям.**
- [ ] **Step 3: Отчёт**: список файлов, тестов и команд, которые пользователь запустит вручную.

---

## Self-review

- Покрытие spec: п.5.1 порядок — Task 6/7; 5.2 пирамида — Task 3; 5.3 blur/сдвиг — Task 1/6/7; 5.4 micro — Task 5/6/7; 5.5 параметры — Task 2; 5.6 хранение/жизненный цикл — Task 3/4; 5.7 код/тесты — Tasks 1–8.
- Типы/имена: `PAINT_LAYERS_CURVATURE_LEVELS_NUM` (public), `PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM/BANDS_NUM` (kind), `mesh_map_levels`, `BKE_mesh_maps_curvature_levels_*`, `BKE_paint_material_mesh_map_atlas_image_get` — используются одинаково во всех задачах.
- Review Focus: каждый пункт привязан к тесту в Task 3/5/6/7/8.
- Пропорция: план фиксирует интерфейсы и проверки; тела функций — на исполнителе.
