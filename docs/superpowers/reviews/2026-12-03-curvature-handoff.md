# Curvature + generators: handoff для ручного тестирования

Дата: 2026-12-03
Состояние: реализация завершена, все автотесты зелёные (494/494). Ручного UI-тестирования ещё не было.
Ветка: `Global-Sculpt-Mode-Mesh-V5-Merge-Patch`
База: `d60262f7312` (до работы), HEAD: `1d64f30f568` (+ этот docs-коммит).

## 1. Коммиты

| Коммит | Что |
|---|---|
| `c134037a484` | Curvature: SP-parity multiscale (P0+P1) |
| `602ba48e14d` | Generator: AO and Edge (Split_Patch 02) |
| `b124a12ec20` | Generator: Object Random and Facing (Split_Patch 03) |
| `fd2a558378f` | Generator: Position (Split_Patch 04) |
| `5598b2e0d08` | Generator: Thickness (Split_Patch 05) |
| `63b9fc802dd` | Generator: UV Border (Split_Patch 06) |
| `fc0f99d7b79` | Generator: Dirt, Edge Wear and Dust (Split_Patch 07) |
| `1d64f30f568` | Generator: Magic (Split_Patch 08) |

`09_misc_out_of_scope.patch` **не применялся**: это временная диагностика (`TODO remove`),
UI-синк каналов и link-append guard — не генераторы.

## 2. Сборка, запуск, тесты

Инструкция: `.MyTaskAndDoc/_Test_Build/TEST_BUILD_INSTRUCTION.md`.
Сборка: `D:\Blender_VERSE\build_windows_Full_Tests_x64_vc17_Release`.
Только PowerShell, `--parallel 2`, только нужные таргеты.

```powershell
Set-Location D:\Blender_VERSE\build_windows_Full_Tests_x64_vc17_Release
cmake --build . --config Release --parallel 2 --target <targets>

$b="D:\Blender_VERSE\build_windows_Full_Tests_x64_vc17_Release"
$a="D:\Blender_VERSE\blender\tests\files"
& "$b\bin\tests\Release\<target>.exe" --test-assets-dir "$a" --test-release-dir "$b\bin\Release"
```

Если `0xC0000135` — скопировать DLL:
```powershell
$l="D:\Blender_VERSE\blender\lib\windows_x64"
Get-ChildItem $l -Filter "*.dll" -Recurse | Copy-Item -Destination "$b\bin\tests\Release" -Force
```

Проверенные таргеты (494 теста, все exit 0): `paint_layers_curvature_levels`,
`mesh_maps_curvature_levels`, `paint_layers_graph_eval_generator`, `paint_layers_composite_mesh_map`,
`mesh_maps_bake`, `graph_eval_anchor_point`, `graph_eval_content_alpha`, `graph_eval_corrections`,
`graph_eval_filters`, `graph_eval_formulas`, `graph_eval_material_row`, `graph_eval_passthrough`,
`graph_eval_test`.

## 3. Curvature — что теперь и как проверять

Модель — TextureCraft/SP, не прежняя telescope-пирамида.

- **Уровни**: blur-radii `[1,2,4,8,16,32,64]` при 2K. В R хранится `0.5+0.5*response`, где
  `response = blurred(deviation)·2√2·size`, coarsen по `step≈radius/2`, clamp после среднего.
  L1..L6 = sizes 1..32; L7 (64) — резерв.
- **Формула**: `response_0` из атласа `(R−0.5)·2`; размеры 1..32 из уровней. Накопление:
  `edges=1−(1−e)(1−w·max(r,0))`, `cavities=1−(1−c)(1−w·max(−r,0))`.
- **Mode**: Edges / Cavities / Dual (`1−(1−e)(1−c)`) / Unprocessed (`0.5+0.5(e−c)`).
- **Веса**: 0..1, дефолт `[1, .85, .7, .55, .4, .25, .15]`. Это **не identity**: при всех 1
  генератор даёт широкий отклик, как в SP.
- **Global Blur**: 9-tap пост-блюр фактора (3×3, шаг radius/2), радиус `blur·72/2048` UV.
  `blur=0` — узлов нет; `0↔>0` — один rebuild; внутри >0 — uniform.
- **Global Balance** (−1..1): range-remap; **Global Contrast** (0..1): сужение диапазона.
  При вырожденном диапазоне (`balance=±1`, `contrast=1`) — ступенька по середине, не NaN.
- **Micro**: signed divergence из `World Space Normals` (4 тапа в `micro_radius`), добавляется
  к `response_0` до accumulation. Height-путь отсутствует (P2). Intensity 0 — нейтраль.
- **Локальные** Contrast/Brightness/Invert — после Mode, перед Global Blur.

**Чек-лист Curvature:**
1. Запечь Curvature (и World Space Normals для micro) в Layer Material → Mesh Maps.
2. Режимы: Edges/Cavities/Dual/Unprocessed дают различимые картинки; Dual = union, Unprocessed
   подписан (впадины тёмные).
3. Веса: Sharp 0/1, Huge 0/1 меняют **ширину/заливку**, а не только контур; все 1 — не пусто.
4. Global Blur 0/0.5/1 — плавное смягчение без октавных скачков; Balance ±0.5/±1; Contrast 1.
5. Micro: intensity 0/0.5/1 с normal-атласом; без атласа — без изменений.
6. Старый .blend без новых параметров: грузится, строка рисуется, вид может измениться
   (дефолты новые — это ожидаемо).
7. UDIM: второй тайл; non-tiled атлас (drop image slot).
8. 4K: время построения уровней и память (~150 МБ на слот) — замерить.

## 4. Генераторы (подтипы)

| # | Генератор | Атлас/вход | Ключевые параметры |
|---|---|---|---|
| 11 | Curvature | CURVATURE (+ NORMAL_WORLD) | Mode, 7 весов, Global Blur/Balance/Contrast, micro |
| 12 | Ambient Occlusion | AO (скаляр R) | Contrast/Brightness/Invert |
| 13 | Edge | EDGE (скаляр R) | Contrast/Brightness/Invert |
| 14 | Object Random | ID_OBJECT (RGB → mean) | Contrast/Brightness/Invert |
| 15 | Facing | NORMAL_WORLD (вектор) | Direction/…, Contrast/Brightness/Invert |
| 16 | Position | нет атласа (start/end/axis/space) | Start, End, Axis, Space, Contrast/Brightness/Invert |
| 17 | Thickness | THICKNESS (скаляр R) | Contrast/Brightness/Invert |
| 18 | UV Border | UV_BORDER (дистанция) | Invert (дефолт On = белый у шва), Contrast/Brightness |
| 19 | Dirt | AO (+ grunge) | Mode/порог/… |
| 20 | Edge Wear | CURVATURE + AO | Mode, ширина/уровни, AO-вес |
| 21 | Dust | NORMAL_WORLD | Mode/порог/… |
| 22 | Magic | процедура (scale/distortion/depth) | Scale, Distortion, Depth |

Подробности параметров каждого — в схемах `paint_layers_kind_generators.cc` и в патчах
`Split_Patch/0X_*.patch`.

## 5. Что проверить вручную по каждому

**AO (12):** AO-атлас запечён; белое — открыто, тёмное — углы. Invert/Contrast/Brightness
адекватны; без атласа строка не ложится.

**Edge (13):** EDGE-атлас (Bevel normal’s break). Это **не** Edge Wear: тонкая кромка, не
curvature-driven. Проверить инверсию/контраст.

**Object Random (14):** каждый объект — стабильный серый; Object ID запечён. Hue/цвет ID
смешивается в среднее (ожидаемо).

**Facing (15):** направление (параметр) + World Normals; поворот объекта/направления меняет
маску. Сверить с TextureCraft Direction/Light (там другая модель — это осознанно).

**Position (16):** Start/End/Axis/Space; Z/Object по умолчанию может не покрыть весь объект —
двигать start/end. Scale X на прогулку не влияет.

**Thickness (17):** толщина из ray-marched bake; **bake пишет сырую дистанцию**, не 0..1 —
если выглядит «пересвеченной/тёмной», это bake, не генератор.

**UV Border (18):** bake UV_BORDER; Invert On — белый у шва, Off — сырая дистанция.
Проверить UDIM 1002; заполнение однопоточное (4K — секунды).

**Dirt (19):** AO + grunge window/noise; порог/софт; сравнить с SP Dirt (модель упрощена).

**Edge Wear (20):** Curvature + AO; Edges/Cavities/Dual; без ladder Dual/Unprocessed читают
raw-атлас (отличие от Curvature-семантики).

**Dust (21):** World Normals; верхние поверхности; порог/софт.

**Magic (22):** Scale/Distortion/Depth; сравнить с Blender Magic node. CPU и GPU могут
различаться на больших координатах (`fmod` в GLSL/Cycles vs CPU) — это pre-existing.

## 6. Известные отклонения и риски (по важности)

1. **Global Blur — 9-tap приближение** texture-space blur; на радиусе ~72 px @2K возможны
   ступени. Если качество не устроит — P2: вынести генератор в текстуру (3 box pass).
2. **Micro только на finest response**, height-путь отсутствует; уровни общие на материал,
   поэтому micro не участвует в широких размерах. P2 — per-row micro-уровни/height.
3. **Базовый бейк Curvature** — Pointiness/Normal Filter, не ray-based Mesh как в
   TextureCraft/SP; форма и ширина краёв могут отличаться. P2.
4. **Edge ≠ Edge Wear**: у нас отдельный скалярный `MA_MESH_MAP_EDGE` (bevel-break); в
   TextureCraft EdgeWear — curvature-driven. Это осознанное расхождение.
5. **Thickness bake** пишет сырую дистанцию (не нормирует 0..1) — поведение ветки.
6. **Compound Dirt/Edge Wear/Dust** — упрощённая модель из патча: нет полной
   SP/TextureCraft-формулы (open_area, blur levels, WearScan); lacunarity/offset/gain шума
   зашиты константами.
7. **Object Random** — среднее RGB ID-карты; HueShift смешивает оттенок.
8. **Magic** — CPU/GPU `fmod` расхождение на больших координатах (pre-existing).
9. **UV Border** — fill однопоточный; `estimate_bytes` не учитывает временные буферы.
10. **Partially baked UDIM normal map**: CPU micro = 0, GPU может прочитать sentinel —
    возможно расхождение на недозапечённых тайлах.
11. **Тестовый артефакт** (уже учтён в тестах): generated **byte**-атлас, записанный до
    создания row, регенерируется в blank. В ручных сценариях писать/назначать атлас после
    создания слоя; для своих тестов — `mark_dirty`/full_update.
12. **Построение уровней** — на главном потоке (regen/bake end); 4K может дать hitch;
    память ~150 МБ на слот. P2 — job.
13. **Старые материалы** получают новые дефолты Curvature (вид меняется) — согласовано.

## 7. Отладка

- Логи: `CLOG` категория `bke.paint_layers` (см. `CLG_log.h` в build generator/chain).
  Временно можно добавить `CLOG_WARN` в `generator_mesh_map_read_ensure`/`mask_factor_ensure`,
  но в `09_misc` такие диагностики помечены `TODO remove` — не коммитить их.
- Если генератор не ложится: проверить, что атлас запечён и слот назначен; для mesh-map
  генераторов `paint_layer_generator_lays` требует atlas.
- Если уровни «не работают»: `BKE_mesh_maps_curvature_levels_valid(slot)`; после смены атласа
  ключ `session_uid+pixel_version` инвалидирует лестницу; regen/bake end её пересобирают.
- Если CPU и GPU расходятся: сверить, что оба читают один атлас (Non-Color, 8-бит/float),
  UV-тайл и `micro_radius`; тесты `curvature_parity_*` — первая точка.
- Быстрый прогон одного теста:
  `--gtest_filter="PaintLayersGraphEvalTest.curvature_*"` / `"*ao*"` / `"*edge*"`.

## 8. Карта файлов

- Формулы/схемы: `intern/paint_layers/paint_layers_kind.hh`,
  `.../paint_layers_kind_generators.cc`.
- Граф: `.../paint_layers_generate_build_generator.cc`, `..._build_intern.hh`,
  `..._generate_topology.cc`.
- CPU-композит: `intern/paint_material_composite_generator.cc`,
  `intern/paint_layers/paint_layers_composite.cc`.
- Уровни Curvature: `intern/mesh_maps/mesh_maps_curvature_levels.cc` (+ `BKE_mesh_maps.hh`).
- Бейк: `intern/mesh_maps/mesh_maps_bake.cc`, `BKE_mesh_maps_bake.hh`,
  `BKE_mesh_maps_types.hh`, `editors/object/mesh_map/mesh_map_bake.cc`.
- Registry/spec: `.../paint_layers_generator_registry.cc`, `.../paint_layers_generator.cc`.
- DNA/RNA: `makesdna/DNA_material_types.h`, `makesrna/intern/rna_material.cc`,
  `rna_material_mesh_maps.cc`.
- Тесты: `intern/paint_layers/tests/`, `intern/mesh_maps/tests/`.
- Документы: `docs/superpowers/specs/2026-12-03-curvature-sp-parity-design.md`,
  `docs/superpowers/reviews/2026-12-03-curvature-vs-texturecraft.md`,
  `docs/superpowers/plans/2026-12-03-curvature-sp-parity-and-generators.md`.

## 9. Что осталось (P2)

- Height-путь micro (новый height-атлас) и micro-уровни.
- Ray-based Mesh Curvature bake (как TextureCraft/SP).
- Уровни 128/Edge Wear; точный texture-space Global Blur (3 box pass).
- Полные compound-формулы Dirt/Edge Wear/Dust.
- Job-ификация построения уровней, per-tile lazy, экономия памяти.
- UI-группировка весов/micro, подписи Mode.
