# Curvature: SP-паритет — P0 (формула/global) + P1 (уровни/micro)

Дата: 2026-12-03
Статус: реализовано (A1–A5)
Основание: `docs/superpowers/reviews/2026-12-03-curvature-vs-texturecraft.md`

## 1. Зачем

Текущий генератор Curvature ведёт себя не как Substance Painter: слайдеры Sharp…Huge
смешивают размытия (Laplacian-реконструкция), при дефолтных весах 1 лестница вообще не
влияет, широкие размеры рисуют контур вместо заливки, Global Blur — октавный сдвиг, micro —
после полос. Нужно заменить оператор на multiscale-response, как в TextureCraft/SP.

## 2. Цели / не-цели

**Цели (P0):**
1. Per-size response вместо telescope-полос: `response_i = blurred_deviation_i · 2√2·size_i`.
2. Раздельные `edges`/`cavities` и screen-accumulation; Mode: Edges / Cavities / Dual (union) /
   Unprocessed (signed).
3. Дефолтные веса как в SP/TextureCraft: `[1, .85, .7, .55, .4, .25, .15]` (0..1).
4. Global Blur — настоящий пост-блюр маски; Global Balance — range-remap, не clamp-add.
5. CPU/GPU-паритет.

**Цели (P1):**
6. Билдер уровней: blur-radii `[1,2,4,8,16,32,64]` текселов при 2K, deviation, padding по
   coverage, 3 box pass, coarsen step, response-кодирование в 8 бит, UDIM/non-tiled.
7. Micro: signed divergence из World Space Normals, добавляется к finest response **до**
   accumulation и Mode (единый масштаб; height-путь — P2).

**Не-цели (P2):**
- Height-путь micro (нужен новый height-атлас), ray-based Mesh bake, уровни 128/Edge Wear.
- Точный multi-pass texture-space blur (см. §7).
- Пересборка уровней под micro (уровни остаются общими на материал; §4.3).

**Анти-цели:**
- Возврат `Σw=1 → L0`.
- Перестройка графа при движении весов/balance и при движении blur внутри `>0`
  (переход `0↔>0` — один rebuild).
- Хранение уровней в полном разрешении без coarsen.

## 3. Что меняется по сравнению с текущим

| | Сейчас | Станет |
|---|---|---|
| уровни | half-res mip, 7 шт | blur radii, 7 шт, coarsen |
| веса | telescope `L_k−L_{k+1}` | response на радиус + accumulation |
| при w=1 | ровно `L0` | широкий отклик (не identity) |
| Mode | один скаляр | edges/cavities раздельно |
| Global Blur | сдвиг лестницы | пост-блюр маски (9 taps) |
| Global Balance | clamp-add | range-remap |
| micro | после полос, normal, 4 taps | до accumulation, signed divergence |
| дефолт весов | все 1 | `[1,.85,.7,.55,.4,.25,.15]` |

## 4. Решения

### 4.1 Уровни: blur-radii и response-кодирование

Для каждого curvature-атласа строятся 7 уровней (L1..L7) с радиусами при 2K:
`[1, 2, 4, 8, 16, 32, 64]`. Размер радиуса в текселях атласа:
`radius = round(size_2k · tile_size / 2048)` (для 2K = size, для 4K = 2·size).

Шаги построения (на тайл, внутри блока UV-тайла):
1. `deviation = atlas.R − 0.5`; alpha атласа — coverage (margin бейка уже расширен).
2. Padding: каждый непокрытый тексель получает значение ближайшего покрытого **внутри
   того же тайла**; пустой тайл → 0.
3. Blur: 3 box pass по X и 3 по Y, окно радиуса; на краях тайла — clamp; нормировка доли
   окна внутри тайла (как `window_inside`), чтобы остров не темнел.
4. `response = blurred_deviation · 2√2 · size_2k` (без clamp — иначе насыщенные края теряют
   силу при усреднении).
5. Coarsen: `step = max(radius/2, 1).next_power_of_two()`, уменьшать, пока не делит сторону
   тайла; среднее по `step×step` уже по `response`, затем `clamp(response, −1, 1)`.
6. Хранение: 8-битное Non-Color internal-изображение, тайлы как у атласа, разрешение
   `ceil(tile_size/step)`; `R=G=B=0.5+0.5·response`, `A=255`.

Почему response-кодирование: gain `2√2·size` (до 90 при size=32) усилил бы 8-битный шум
deviation в 90 раз. Если хранить уже умноженный и зажатый response (±1), 8 бит дают 1/255
по итоговому отклику — визуально достаточно и память мала. Граф/CPU читают `2·R−1` без gain.

Уровень L7 (64) пока не используется семью весами (sizes 0..32) — он строится для будущего
Edge Wear/Global Blur; стоимость мала (step 32).

### 4.2 Формула

```
sizes   = [0, 1, 2, 4, 8, 16, 32]          # 7 весов
weights = Sharp…Huge                        # 0..1, дефолт [1,.85,.7,.55,.4,.25,.15]

edges = cavities = 0
for i in 0..6:
  if i == 0: response = clamp((atlas.R − 0.5)·2, −1, 1)
  else:      response = level[i-1].R·2 − 1   # уже с gain и clamp
  w = clamp(weights[i], 0, 1)
  edges    = 1 − (1−edges)    · (1 − w·max(response, 0))
  cavities = 1 − (1−cavities) · (1 + w·min(response, 0))   # см. ниже
```

Для cavities в TextureCraft: `cavities = 1−(1−cavities)(1−w·clamp(−response,0,1))`.
Записываем эквивалентно: `1−(1−cavities)(1 + w·min(response,0))`, т.к. `min(response,0) ≤ 0`.

Micro в finest response: `response_0 = clamp(response_0 + micro_term, −1, 1)` (см. §4.3).

Mode:
- Edges: `edges`
- Cavities: `cavities`
- Dual: `1 − (1−edges)(1−cavities)`
- Unprocessed: `0.5 + 0.5·(edges − cavities)`

Локальные Contrast/Brightness/Invert остаются хвостом после Mode (как сейчас), затем
Global Blur/Balance.

### 4.3 Micro (P1, normal-only)

Уровни общие на материал/слот и **не включают** micro: разные строки могут иметь разные
micro-настройки. Поэтому micro применяется в шейдере/CPU к **finest response**:

```
divergence = Sobel/central difference по World Space Normals в UV-радиусе micro_radius
micro_term = micro_intensity · micro_scale · divergence
response_0 = clamp(response_0 + micro_term, −1, 1)
```

- Signed: выпуклости → edges, впадины → cavities.
- Участвует в accumulation/Mode, т.е. в sharp-краях; широкие уровни micro не видят.
- Height-путь и micro-уровни (blurred micro) — P2. В отчёте отмечено как отличие от
  TextureCraft.
- Нет normal-атласа → term = 0, поведение как без micro.

### 4.4 Global Blur / Balance

**Global Blur** — пост-блюр итогового фактора (после Mode и локального хвоста):

```
radius_uv = blur · 72 · tile_size / 2048 / tile_size   # = blur·72/2048
factor = среднее 9 taps по сетке 3×3 с шагом radius_uv/2 (box), Extend
```

- Классификация гибридная: в топологический хэш входит только признак `blur > 0`.
  При `blur = 0` узлы блюра не строятся (дефолт, нулевая цена); переход `0 ↔ >0` — один
  rebuild. Само значение blur — uniform: движение внутри `>0` граф не перестраивает.
- `blur > 0` — 9 копий вычисления фактора (6 чтений уровней + accumulation каждая).
  Дорого, но включается осознанно.
- Это приближение texture-space blur (9 taps вместо 3 box pass); для больших радиусов
  возможны ступени — см. §7.

**Global Balance** — range-remap после blur:

```
b01 = 0.5 + 0.5·balance            # balance −1..1
low = max(1 − 2·b01, 0)
high = min(2 − 2·b01, 1)
factor = clamp((factor − low)/(high − low), 0, 1)
```

**Global Contrast** (0..1, дефолт 0) — сужение того же диапазона:
`keep = 1−contrast; low' = mid−(mid−low)·keep; high' = mid+(high−mid)·keep`.
Добавляем, т.к. входит в тот же range-remap и дёшев.

Границы: `b01 = clamp(0.5+0.5·balance, 0, 1)`. Если после balance/contrast
`high' − low' < 1e-6`, результат — ступенька по середине:
`factor = (factor >= mid) ? 1 : 0`, `mid = (low'+high')/2`. Это предел формулы при
`balance = ±1` или `contrast = 1` (а не NaN/деление на ноль); на `balance = 1` всё белое,
на `balance = −1` всё чёрное, кроме ровно 1.

Порядок: Mode → локальные Contrast/Brightness/Invert → Global Blur → Balance/Contrast →
ramp.

### 4.5 Параметры, диапазоны, дефолты

| Параметр | Диапазон | Дефолт |
|---|---|---|
| Sharp…Huge | 0..1 | 1, .85, .7, .55, .4, .25, .15 |
| Global Blur | 0..1 | 0 |
| Global Balance | −1..1 | 0 |
| Global Contrast | 0..1 | 0 |
| Micro Intensity | 0..1 | 0 |
| Micro Radius (UV) | 0..0.1 | 0.005 |
| Micro Scale | 0..10 | 1 |
| Contrast / Brightness / Invert | как сейчас | как сейчас |
| Mode | Edges/Cavities/Dual/Unprocessed | Edges |

Старые файлы без новых параметров получают дефолты (визуально новый вид — это цель).
Параметры по имени, миграция не нужна.

### 4.6 Хранение и жизненный цикл

- Остаются `MaterialMeshMapSlot::curvature_levels[7]`, internal 8-битные Non-Color Images,
  ключ `session_uid + pixel_version`, `ensure/valid/clear/purge`, сборка после бейка/назначения,
  regen-ensure.
- Тестовая фикстура: generated **byte**-атлас, записанный до `add_generator_layer` (создание
  bake-карт строки), регенерируется из blank-цвета и читается нулём. Поэтому атлас создаётся и
  пишется после строки/материала; тесты дополнительно проверяют записанное значение и
  чувствительность фактора к перезаписи атласа. Float-атласы этой регенерации не подвержены.
- Граф при regen вызывает `ensure_material`, а CPU-describe уровни не строит. Паритетные тесты
  либо заранее вызывают `ensure`, либо берут неквадратный атлас (ladder refused), чтобы обе
  стороны читали атлас.
- Меняется только содержимое/формат уровней и формула. Библиотека/CMake/DNA не меняются.
- Уровни строятся из baked curvature без micro; micro — в шейдере.
- Память: 7 уровней с coarsen ≈ 2.3× одного RGBA8-атласа (4K ≈ 150 МБ); 2K ≈ 37 МБ.
- Per-tile eager (как сейчас); ленивость по тайлам — P2.

### 4.7 CPU/GPU и граф

- Общая формула в `paint_layers_kind.hh`: `curvature_response`, `accumulate`, `mode`,
  `global_balance`, `micro_term`.
- CPU-фактор читает уровни (R), собирает response/edge/cavity/mode, micro, blur taps (9
  вычислений), balance.
- Граф: 6 Image Texture уровней + finest; accumulation ~6× (mul/add/max); Mode switch
  (shape); micro (4 taps normal); blur 9× (shape-gated); balance/contrast math.
- Узлов станет меньше, чем текущие ~700 (нет tent/shifted), но 9-tap blur добавляет копии.
- Тесты паритета обязательны.
- Отсутствие уровней: и CPU, и GPU используют `response_0` (атлас) для всех размеров, а не
  «нейтральный/чёрный» уровень. Граф строит чтения уровней только если
  `BKE_mesh_maps_curvature_levels_valid(slot)`; иначе все размеры читают атлас. Builder обязан
  повторять набор тайлов атласа; `valid` проверяет набор тайлов, поэтому отсутствующий тайл
  уровня = невалидный набор → fallback на атлас с обеих сторон (а не sentinel Image Texture).

### 4.8 Что сохраняем

Слоты, ensure/valid/clear/purge, ключи, UI-имена Sharp…Huge, IDProperty-параметры,
parity-инфраструктуру, margin/dilate бейка. Переписываем: `mesh_maps_curvature_levels.cc`
(builder), `paint_layers_kind.hh` (формулы), `paint_layers_generate_build_generator.cc`
(граф), `paint_material_composite_generator.cc` (CPU), тесты.

## 5. Влияние на интерфейсы

- `PAINT_LAYERS_CURVATURE_LEVELS_NUM` остаётся 7 (L1..L7); используются L1..L6, L7 — резерв.
- Payload `mesh_map_levels[7]` — без изменений.
- `paint_layer_generator_curvature_*` — новые функции; старые удаляются/заменяются.
- Mode enum сохраняется; меняется семантика Dual/Unprocessed (по SP).
- Global Contrast — новый параметр (12-й), `PARAM_MAX` 25 → 27.
- UI: добавить Global Contrast; подписи Mode можно оставить.

## 6. Тесты и приёмка

1. Формула: response/gain/clamp; accumulation; Mode (4); edge/cavity раздельность; micro
   signed; balance range-remap; contrast; blur taps (radius 0/0.5/1).
2. Билдер: радиусы/step/coarsen/response-кодирование; padding по coverage; tiled/non-tiled;
   UDIM; пустой тайл; 8-бит/Non-Color/internal; идемпотентность; инвалидация.
3. Паритет CPU/GPU: крайности весов/blur/balance/micro; отсутствие уровней/нормалей.
   Паритет дополнительно обязан падать на пустом/изменённом атласе: тесты проверяют записанное
   значение и перерисовку атласа, а не только согласие двух сторон.
4. Границы `balance = ±1` и `contrast = 1` → ступенька, не NaN; `blur` 0↔>0 — один rebuild,
   движение внутри >0 — без rebuild; отсутствие уровней/тайла — обе стороны читают атлас.
5. Старые строки: дефолты применяются; падения нет (визуально новый вид — ожидаемо).
6. Производительность: blur=0 без taps; 4K память/время билдера — замерить.

## 7. Риски и открытые вопросы

- **9-tap blur** — приближение; на radius ~72 px возможны ступени. Точный multi-pass
  texture-space потребует вынести генератор в текстуру (P2). Если качество не устроит —
  fallback: crossfade к уровню 64 (дешевле, но не настоящий blur).
- **Micro не участвует в широких уровнях** (общие уровни на материал). Для полного
  паритета нужны per-row micro-уровни (память/перестройка) — P2.
- **Базовый бейк** остаётся Pointiness/Normal Filter; расхождение с ray-based SP останется (P2).
- **4K память** ~150 МБ на слот; при нескольких материалах суммируется.
- **Время билдера**: 3 box pass × 7 уровней на главном потоке — возможен hitch (P2: job).
- **Старые веса**: дефолт меняет внешний вид существующих материалов — согласовано.

## 8. План внедрения (после согласования)

1. **Атомарно:** новый билдер уровней (radii, padding, box×3, coarsen, response-encoding) +
   новая формула/Mode/defaults в `kind.hh`, CPU/GPU. Старые mip-уровни несовместимы с новой
   формулой, поэтому это один шаг; тесты обновляются вместе.
2. Global Blur (9-tap, hybrid shape) + Balance/Contrast (range-remap, границы) + тесты.
3. Micro P1 (signed divergence в finest response) + тесты.
4. Паритет/регрессия, обновление design/plan, прогон тестов по инструкции.
