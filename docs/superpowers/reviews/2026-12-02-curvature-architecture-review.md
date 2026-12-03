# Архитектурное ревью: Curvature multiscale + Micro Details

**Дата:** 2026-12-02
**Ревьюер:** независимый LLM-агент (senior Blender/C++ архитектор)
**Объём:** 26 файлов из §3.1 брифа (3 новых прочитаны целиком, 20 изменённых — по diff `HEAD`, 3 файла тестов), design doc и plan — как эталон требований
**Режим:** read-only, без сборки, без git-команд, меняющих состояние

---

## 1. Вердикт

⚠️ **Мержить можно** — Critical-находок нет, архитектура образцовая для этого форка: слои DNA/BKE/editors выдержаны, владение ID аккуратное (включая нестандартную, но корректную схему отложенного освобождения уровней `PendingLevelFree`/`purge`), CPU/GPU-формулы сверены построчно и совпадают, паритет закрыт тестами, дефолты воспроизводят прежнее поведение.

Что улучшить в первую очередь: (1) тихая деградация не-квадратных атласов и UDIM-тайлов разных размеров до «только L0» без какого-либо сообщения; (2) расхождение CPU/GPU на нечитаемом тайле атласа нормалей — компромисс осознанный, но семантику стоит выровнять или явно закрепить в design doc; (3) устаревший комментарий `BKE_mesh_maps_curvature_levels_valid`, противоречащий реализации; (4) дыра в тестах — нет CPU/GPU-паритета на втором UDIM-тайле.

Ни одна из находок не блокирует merge: все они — качество/надёжность/производительность, а не потеря данных или падение.

---

## 2. Сводная таблица находок

| ID | Severity | Область | Файл:строка | Суть | Рекомендация | Усилие |
|----|----------|---------|-------------|------|--------------|--------|
| A1 | Medium | Корректность/fallback | `mesh_maps_curvature_levels.cc:220-221, 241-242` | Не-квадратный атлас или UDIM-тайлы разных размеров → лестница молча не строится, все полосы читают L0, `ensure` безуспешно ретраится на каждом regen | Поддержать per-axis размеры или сообщать об отказе;详见 детали | M |
| A2 | Medium | Паритет CPU/GPU | `paint_material_composite_generator.cc:141-163` vs `paint_layers_generate_build_generator.cc:247` | Нет тайла нормалей у данного UV: GPU домешивает нейтральный 0.5, CPU пропускает micro целиком — маски расходятся | Выровнять семантику (CPU: нет тайла → нейтральный half) или закрепить в doc | S |
| A3 | Medium | Производительность GPU | `paint_layers_generate_build_generator.cc:247-397` | Micro-ветка исполняется при `micro_intensity=0`: 4 чтения нормалей + ~15 узлов на пиксель впустую у каждой Curvature-строки с запечёнными нормалями | Сделать «micro включён» shape-параметром (rebuild на toggle) | S/M |
| A4 | Medium | Производительность describe | `paint_layers_composite.cc:812-868` | `describe_only` делает до 9 `BKE_image_acquire_ibuf` на строку (атлас + 7 уровней + secondary) на каждый хэш-проход | Приемлемо; оптимизировать ключи уровней без acquire (P2) | M |
| A5 | Medium | Пробел тестов | `paint_layers_graph_eval_generator_test.cc` | Нет CPU/GPU-паритета на втором UDIM-тайле строки (CPU копирует именованный тайл, GPU выбирает по целой части UV) | Добавить parity-тест с UV в тайле 1002 | S |
| A6 | Low (док) | Документация API | `BKE_mesh_maps.hh:133-136` | Комментарий `valid()`: «Says nothing about their pixels» — противоречит реализации, которая сравнивает uid + `pixel_version` именно как ключ свежести пикселей | Поправить комментарий | S |
| A7 | Low | Производительность графа | `paint_layers_generate_build_generator.cc:81-147` | ~120 tent-узлов, хотя tent зависит только от `offset−k ∈ −7..7` → нужно 15 общих узлов; экономия ~400 Math-узлов | Memoize tent по смещению (P2) | M |
| A8 | Low | Отзывчивость UI | `mesh_map_bake.cc:71-97` (editors), `paint_layers_generate_regen.cc:1980+` | Построение 7 уровней синхронно на главном потоке (bake end / regen): на атласе 4096² это заметный hitch | Job-ифицировать построение (P2) | M |
| A9 | Low | Формат файла | `DNA_material_types.h:2544+` | 7 уровней пишутся в .blend как generated-Image-ID (пиксели не пишутся, но ID-блоки — да) и после загрузки гарантированно удаляются и пересобираются | Соответствует конвенции internal-карт форка; можно исключать из записи | S |
| A10 | Low | DNA-гигиена | `DNA_material_types.h` | Литерал `[7]` в DNA против общей константы; в DNA лежат runtime-ключи (session uid) | Осознанно; дополнить комментарий DNA про цену смены числа уровней | S |
| A11 | Low | Стиль BKE | `mesh_maps.cc:387-417` | `BKE_mesh_maps_slot_image_set_slot`/`slot_remove` читают глобальный `G_MAIN` внутри BKE | Соответствует существующей конвенции форка; в upstream принято передавать `Main` | S |
| A12 | Low | Пробел тестов | `paint_layers_graph_eval_generator_test.cc:549+` | Нет проверки, что ручное назначение через `BKE_paint_layers_generator_map_image_set` оставляет валидную лестницу | Добавить assert `levels_valid` после назначения | S |

Critical/High-находок: **нет**. Каждая находка ниже раскрыта с доказательством.

---

## 3. Детали находок

### A1. Не-квадратный атлас и UDIM-тайлы разных размеров молча выключают полосы
- **Severity:** Medium
- **Confidence:** high (механизм читается из кода напрямую)
- **Файл:** `source/blender/blenkernel/intern/mesh_maps/mesh_maps_curvature_levels.cc:220-221` (`level_build`: `source_size_x <= 0 || source_size_x != source_size_y → nullptr`), `:241-242` (для каждого тайла — `write_level_tile(source, *dest, tile, source_size_x, dest_size)`, где `source_size_x` — размер **базового** тайла) и `:436` (`valid()`: `atlas_w <= 0 || atlas_w != atlas_h → false`).
- **Что не так:** бейк создаёт квадратные атласы, но API слота принимает любое изображение (RNA-слот «Drop image» из правки UI). Присвоение не-квадратного атласа → `ensure` очищает лестницу и возвращает false; `regen` вызывает `ensure_material` **до** root hash на каждом проходе, т.е. на каждом regen делает полный безуспешный проход по слоту. Пользователь не получает ни ошибки, ни признака, что 10 новых слайдеров ничего не делают — все полосы читают L0. Аналогично UDIM: `read_tile_red` требует `ibuf->x == expected_size`, поэтому тайл не базового размера рушит весь уровень («всё или ничего», компромисс §7.4) — и лестница не строится вообще, хотя другие тайлы читаемы.
- **Почему важно:** это единственный путь, где фича молча отсутствует на разумном входе; диагностика нулевая.
- **Как исправить:** минимум — `BKE_report`/`printf`-диагностика и однажды выставляемый флаг отказа, чтобы `ensure` не ретраился; правильно — halving per axis (`max(4, w>>i)`, `max(4, h>>i)`) и per-tile ожидаемый размер (`BKE_image_get_size` у каждого тайла) вместо размера базового.
- **Как проверить:** тест с атласом 64×32 и с двух-тайловым атласом 16/32: сейчас `levels_valid == false`; после правки — уровни с ожидаемыми размерами.
- **Усилие:** M

### A2. Нет читаемого тайла нормалей: GPU домешивает нейтральный пол, CPU пропускает micro
- **Severity:** Medium
- **Confidence:** medium (механизм CPU — high; точное значение, которое Image Texture отдаёт для отсутствующего UDIM-тайла, без сборки не проверить — принята гипотеза «чёрный»)
- **Файл:** CPU: `source/blender/blenkernel/intern/paint_material_composite_generator.cc:140-163` — describe копирует secondary поименованно на тайл; у отсутствующего тайла `mesh_map_atlas_copy_get` возвращает пустой ref → `secondary == nullptr` → ветка пропущена целиком. GPU: `paint_layers_generate_build_generator.cc:247` — ветка строится по факту `secondary_slot->image != nullptr`, и 4 taps читают что бы то ни было (для отсутствующего тайла — по всей видимости, 0,0,0 → `du=dv=0` → `micro = 0.5`), затем `curvature = lerp(curvature, 0.5, intensity)`.
- **Что не так:** на сцене, где запечён только базовый тайл нормалей, а UV строки попадают в 1002: viewport (GPU) сдвигает всю маску к 0.5 пропорционально `micro_intensity`, CPU-композит не меняет ничего. Паритет нарушен ровно на случае, который бриффирован как компромисс §7.5.
- **Почему важно:** «тихо неверный результат» на разумном входе (частично запечённые UDIM); при этом обе стороны формально «правильны» по-своему.
- **Как исправить:** cheapest и самый честный — выровнять CPU c GPU: если secondary-слот имеет изображение, но копия данного тайла не читается, считать `micro = 0.5` (нейтральный пол) и **всё равно** применять lerp по intensity — тогда формула одна при любом состоянии тайлов, и паритет держится автоматом. Альтернатива — строить GPU-ветку с учётом набора тайлов (нельзя — выбор тайла в рантайме по UV). Документировать решение в design doc §5.4.
- **Как проверить:** parity-тест: нормали только в тайле 1001, UV строки в 1001 и 1002, intensity 0.5 → `expect_parity` на обоих.
- **Усилие:** S

### A3. GPU-микроветка исполняется при `micro_intensity = 0`
- **Severity:** Medium (производительность)
- **Confidence:** high
- **Файл:** `paint_layers_generate_build_generator.cc:247-397` — ветка строится по наличию атласа нормалей, а не по значению интенсивности (компромисс §7.6: интенсивность — value-параметр, чтобы слайдер не перестраивал граф). В шейдере все ветки исполняются: 4 чтения текстуры нормалей + декод + clamp + lerp на каждый пиксель каждой Curvature-строки, даже когда `blend = 0`.
- **Что не так:** CPU в этом случае дешевле описывать (describe не копирует secondary при `intensity == 0`, `paint_layers_composite.cc:96-98`), а GPU платит за каждый пиксель. Для материала с одной Curvature-строкой на 4k-вьюпорте это ~16M×4 текстурных чтений, которые ни на что не влияют.
- **Почему важно:** анти-цель «перетаскивание мгновенно» выполнена, но ценой постоянного фонового налога на все материалы, где нормали запечены, а micro выключен (дефолт!).
- **Как исправить:** сделать признак «micro включён» shape-параметром: переключение 0↔>0 — это одно событие, один rebuild графа (как Mode/Invert), а слайдер интенсивности при «включено» остаётся value-параметром и интерактивным. Потеря интерактивности только в момент включения — на практике незаметна. Альтернатива без rebuild: `Mix` c factor=intensity, который GPU-компилятор умеет выкидывать при 0 — ненадёжно.
- **Как проверить:** тест, что при `intensity=0` в группе нет Image Texture нормалей (после правки), и что toggle вызывает ровно один rebuild (topology hash меняется).
- **Усилие:** S/M

### A4. `describe_only` платит до 9 acquire на строку за каждый хэш-проход
- **Severity:** Medium (производительность; компромисс §7.3 признан)
- **Confidence:** high
- **Файл:** `paint_layers_composite.cc:812-868` — на каждый describe-only вызов: `BKE_paint_material_mesh_map_atlas_key_get` (primary, 1 acquire) + 7 × `..._image_key_get` (уровни) + secondary = 9 acquire. Ключи нужны ради `image-uid/pixel_version/width/height/colorspace`.
- **Что не так:** хэш-проход (стек-хэш, presence check) ходит чаще, чем полный describe. У byte-уровней acquire дёшев, но на generated-изображениях он может (пере)создавать ImBuf.
- **Почему важно:** это стоимость каждого redraw-прохода с Curvature-строкой; сейчас приемлемо (уровни 4..2048²), но не масштабируется.
- **Как исправить:** P2: ключ уровня строить из полей, которые уже проверены `ensure`/`valid` (размер уровня выводим из размера атласа; `pixel_version` уровня брать из `runtime` без acquire — acquire нужен только для width/height, а их `ensure` уже валидировал). Либо кэшировать ключи по указателю изображения в проходе.
- **Как проверить:** бенчмарк describe-only до/после.
- **Усилие:** M

### A5. Нет паритета CPU/GPU на втором UDIM-тайле
- **Severity:** Medium (пробел тестов)
- **Confidence:** high
- **Файл:** покрытие: `mesh_map_atlas_copy_reads_the_named_tile` (CPU-копия, `paint_layers_composite_mesh_map_test.cc`) и `levels_repeat_the_atlas_tiles` (уровни). Паритетные тесты (`curvature_parity_*`) используют только одно-тайловый UV.
- **Что не так:** две стороны выбирают тайл принципиально по-разному: CPU — копия именованного тайла (describe передаёт `tile_number`), GPU — Image Texture по целой части UV (в много-тайловом атласе). Механизм UDIM-сдвига координат в графе (`bake_tile_uv_add` и т.п.) в curvature-путь не протестирован паритетом вообще.
- **Как исправить:** добавить `curvature_parity_over_two_tiles`: двух-тайловый атлас с разными значениями, parity в UV обоих тайлов, с уровнями и без.
- **Усилие:** S

### A6. Комментарий `BKE_mesh_maps_curvature_levels_valid` противоречит реализации
- **Severity:** Low (документация публичного API)
- **Confidence:** high
- **Файл:** `BKE_mesh_maps.hh:133-136`: «Whether all seven levels exist and each has the size the atlas resolution implies. **Says nothing about their pixels**; a replaced atlas clears them through …». Реализация (`mesh_maps_curvature_levels.cc:415-476`) первым делом сравнивает `curvature_levels_source_uid` и `curvature_levels_source_pixel_version` — т.е. говорит о пикселях ровно то, что говорит ключ freshness.
- **Почему важно:** читатель API (и будущий ревьюер инвалидации) сделает из комментария вывод «валидация — только по размерам» и пропустит ключевой механизм инвалидации перебейка.
- **Как исправить:** переписать: «…each exists, matches the atlas resolution, tiling and tile set, **and was built from the same atlas pixels (session uid + pixel version)**; a re-bake or a replaced atlas invalidates».
- **Усилие:** S

### A7. Tent-узлы дублируются ~8×
- **Severity:** Low (производительность графа)
- **Confidence:** high
- **Файл:** `paint_layers_generate_build_generator.cc:81-147`: `tent(offset)` строит 4 узла на вызов; `weight(j,k)` вызывает `tent(j-k)`, j∈0..7, k∈0..7 (плюс свёртка j=7: q∈8..14, q−k∈−7..7). Все вызовы зависят только от разности `offset−k ∈ [−7, 7]` — 15 различных значений, а узлов строится ~120.
- **Как исправить:** memoize `NodeOutput` по смещению в `Map<int, NodeOutput>` внутри `generator_curvature_bands_ensure` → ~15 tent-групп вместо 120, суммарно минус ~400 узлов из ~700. Семантика не меняется: узлы идентичны, 只是 share.
- **Как проверить:** `curvature_parity_over_the_bands_and_global_blur` без изменений; счётчик узлов группы.
- **Усилие:** M

### A8. Построение лестницы синхронно на главном потоке
- **Severity:** Low (отзывчивость)
- **Confidence:** high (механизм) / medium (абсолютное время)
- **Файл:** `editors/object/mesh_map/mesh_map_bake.cc:71-97` (end-callback), `paint_layers_generate_regen.cc:1980+` (ensure до root hash).
- **Что не так:** `level_build` читает каждый тайл предыдущего уровня float-буфером целиком и пишет бокс-фильтр. На 4096² это ~сотни мс; в regen-пути это происходит до root hash — то есть в ответ на любое редактирование, вызывающее regen, пока лестница не валидна.
- **Почему важно:** компромисс признан (design §5.6 «бюджет времени» оставлен билдеру); после первого бейка ensure идемпотентен, так что разово.
- **Как исправить:** P2: перенести построение в job (как сам бейк), с `valid()` как fence.
- **Усилие:** M

### A9. Уровни пишутся в .blend как Image-ID и выбрасываются при загрузке
- **Severity:** Low
- **Confidence:** medium
- **Файл:** `DNA_material_types.h:2544+`; writefile не фильтрует `IMA_PAINT_LAYER_INTERNAL_MAP` (grep по blenloader — только versioning_280). Generated-изображения пишутся как ID-дескрипторы без пикселей.
- **Что не так:** формулировка компромисса §7.1 «не пакуются в файл» верна для пикселей, но не для ID-блоков: 7 лишних Image-ID на каждый curvature-слот в файле, которые после загрузки гарантированно пересоздаются (uid атласа новый → valid() false → clear+rebuild). Функционально корректно (ключи работают именно так, как задумано); цена — раздувание списка ID и лишняя работа на load.
- **Как исправить:** опционально: обнулять `curvature_levels[]` и ключи в writefile-путь (аналогично тому, как другие derived-данные вычищаются перед записью). Приоритет низкий: конвенция internal-карт форка уже такова (bake-изображения строк пишутся так же).
- **Усилие:** S

### A10. Литерал `[7]` в DNA и runtime-ключи в DNA
- **Severity:** Low
- **Confidence:** high
- **Файл:** `DNA_material_types.h:2522-2533` — `struct Image *curvature_levels[7]` и два `uint64`-ключа. План (Task 3) сознательно требует литерал; `sizeof`-static_assert (192) пинит раскладку. Смена числа уровней = DNA-правка + версионирование + переписывание всех констант — это «тяжело» и должно быть задокументировано прямо в DNA-комментарии (сейчас комментарий описывает семантику, но не цену смены). Ключ `curvature_levels_source_uid` — runtime-значение (session uid) в DNA: безвредно (mismatch → rebuild), но это стоит назвать в комментарии, как уже сделано для pixel_version.
- **Усилие:** S (дополнить комментарий)

### A11. `G_MAIN` внутри BKE
- **Severity:** Low
- **Confidence:** high
- **Файл:** `mesh_maps.cc:390-395, 412-417` — `BKE_mesh_maps_slot_remove`/`slot_image_set_slot` передают `G_MAIN` в clear. Функция clear корректно обрабатывает `bmain == nullptr`, а `BKE_id_is_in_main` защищает от чужой базы; но глобал в BKE — это паттерн, от которого upstream Blender ушёл (передавать `Main&` через RNA/операторные пути). Внутри форка конвенция уже принятая (`BKE_paint_layers_generator_map_image_set` тоже читает `G_MAIN`), поэтому — только заметка на будущее.
- **Усилие:** S

### A12. Нет теста «ручное назначение атласа строит лестницу»
- **Severity:** Low (пробел тестов)
- **Confidence:** high
- **Файл:** `paint_layers_generator.cc:260-290` — `BKE_paint_layers_generator_map_image_set` вызывает `ensure` при назначении; тест `generator_map_image_assignment_creates_the_slot_and_lays` проверяет слот и lay, но не `BKE_mesh_maps_curvature_levels_valid`. Путь (RNA-панель → назначение → ensure) — один из трёх продакшн-путей построения лестницы и единственный непокрытый.
- **Усилие:** S

---

## 4. Соответствие архитектуре Blender

| Критерий | Статус | Комментарий |
|---|---|---|
| Слои DNA/BKE/RNA/editors | ✅ | DNA без C++; новая логика — в `intern/mesh_maps/`; editors вызывают BKE (`mesh_map_bake_curvature_levels_rebuild` — тонкая обёртка над BKE-функциями), зависимость BKE→editors отсутствует. `MeshMapGeneratorSpec` живёт в intern-заголовке `paint_layers_kind.hh`, публичные `BKE_*`-заголовки минимальны и хорошо документированы. Единственная претензия — `G_MAIN` в BKE (A11), в рамках конвенции форка. |
| Владение ID и user counts | ✅ | `id_us_plus` при рождении уровня + `id_us_min` родового референса → слот владеет ровно одним юзером (тест `levels_halve_and_floor` это пинит). `foreach_id` обходит уровни с `IDWALK_CB_USER` (material.cc) → копирование материала шарит уровни, удаление/ремап — generic-машиной. Реордер в `slot_image_set_slot` (plus нового до clear лестницы) корректно защищает случай «назначаем свой уровень атласом». Схема `PendingLevelFree`/`purge` — нестандартно для Blender, но последовательна: граф держит юзеры через `image_map_node_add` → `id_us_plus`, purge вызывается после rebuild и на fail-пути regen. Двойных `id_us_min` не найдено. |
| DNA layout/versioning | ✅ | `curvature_levels[7]` + 2×uint64 = +72 байта; `static_assert sizeof == 192` (mesh_maps_bake.cc:104) обновлён; выравнивание соблюдено (поля после 8-байтной границы). Старые файлы читаются: новых полей нет → нули → «не построено». Runtime-ключи в DNA — см. A10. |
| Потоки и job-дисциплина | ✅/⚠️ | Построение лестницы — в `end`-callback wmJob и в sync-`exec`, оба на главном потоке; воркер бейка лестницу не трогает. Кэш-копии: проход без лока (describe одним потоком), session-кэш под `std::mutex`, `pixel_version` читается `atomic relaxed`. Синхронное построение на главном потоке — A8 (hitch, не гонка). |
| Теги/нотифаеры | ✅ | Бейк-коммит: `DEG_id_tag_update(SHADING | SYNC_TO_EVAL)` + `NC_IMAGE/NA_EDITED`, `NC_MATERIAL/ND_SHADING`; rebuild лестницы тегает материал повторно с комментарием, почему это второй тег; назначение вручную — `BKE_paint_layers_tag_edited` при смене изображения. Тяжёлой работы в UI-колбэках нет (ensure в назначении — A8-класс, но идемпотентен). |
| Стиль C++/API | ✅ | `namespace blender`, `Span/IndexRange/Vector/Map/Set`, лямбды с «почему»-комментариями высокого качества, `BKE_*`-нейминг в публичном API, `static_assert`-ы на схему/таблицу/раскладку DNA. Мёртвого кода не замечено. Тесты-имена говорят, что проверяется. |

## 5. Готовность к расширению

| Сценарий | Оценка | Что мешает / что сделать |
|---|---|---|
| Новый mesh-map генератор (AO/Edge/Facing) | легко | 5 мест, все перечислены рядом друг с другом и защищены тестом-инвариантом `mesh_map_specs_have_the_schema_and_the_registry_entry`: строка spec (`generator.cc`), DNA-enum, строка схемы + socket-таблица (`kind_generators.cc`), registry-пара `cpu_factor`/`gpu_emit`. `generator_mesh_map_read_ensure`/`_for`/`generator_mesh_map_value_ensure` уже переиспользуемы. `PAINT_LAYER_GENERATOR_PARAM_MAX` поднять при необходимости. |
| Новая полоса/уровень | средне | Константа `PAINT_LAYERS_CURVATURE_LEVELS_NUM` разнесена по 10+ файлам автоматически, **но** DNA — литерал `[7]` + `sizeof`-пин: смена числа уровней = DNA-правка + версионирование старых файлов (A10). Формула bands/valid/ensure масштабируются по константе без правок. |
| Новый входной атлас (третичный) | средне | `MeshMapGeneratorSpec` имеет только primary/secondary; payload — `mesh_map_atlas` + `_secondary`; describe/фактор/граф ветвятся по secondary явно. Добавление tertiary = поле spec + поле payload + три ветки (describe, CPU-фактор, GPU-построение) + socket. Локализовано, но не таблично — приемлемо для одного случая. |
| Смена хранения уровней (derived vs saved) | легко | Потребители ходят только через `BKE_mesh_maps_curvature_level_image` + ключи `curvature_levels_source_*`; построение/валидация/очистка целиком в одном файле (`mesh_maps_curvature_levels.cc`, 488 строк). Смена хранения = правка этого файла + DNA-полей. |
| Новый параметр схемы + миграция | легко | Хранение по имени в `row.system_properties`, дефолты из схемы → старые файлы читают дефолты без миграции (проверено тестом `curvature_new_params_are_value_inputs`). Нужно: enum-индекс, строка схемы, при value — строка socket-таблицы, при необходимости bump `PARAM_MAX` (25). |
| Выход в RNA/UI | легко | Динамическая схема рисует параметры сама; UI-слоты атласов — общая `draw_generator_mesh_map_slots` по spec-таблице (новый генератор получает слоты бесплатно). Уровни в RNA не экспонированы (правильно — derived). |
| Смена формулы Global Blur | средне | Двух реализаций не избежать (CPU `kind.hh` + GPU `bands_ensure`), но они текстуально параллельны (по одной функции на шаг, с перекрёстными комментариями-ссылками) и связаны паритет-тестами по всей сетке blur × весов. Общего IR нет; при переписывании держать паритет тестом `curvature_parity_over_the_bands_and_global_blur`. |

## 6. Корректность и паритет

Сверка CPU (`paint_layers_kind.hh` + `paint_material_composite_generator.cc`) и GPU (`paint_layers_generate_build_generator.cc`) построчно:

| Крайний случай | Статус | Комментарий |
|---|---|---|
| Порядок: bands/blur → micro → Mode → Contrast/Brightness/Invert → Global Balance | ✅ | Обе стороны в одном порядке; Balance — clamped Add в самом конце (GPU: `balanced.node->custom2 = SHD_MATH_CLAMP`). |
| `w=1, blur=0 → L0` | ✅ | Телескоп суммируется в L0 (`shifted[k]−shifted[k+1]` телескопирует); тесты `unit_bands_read_the_atlas`, `curvature_defaults_match_the_bake` (с уровнями и без). |
| `w=0, blur=1 → L7` | ✅ | `curvature_all_band_weights_zero_and_full_blur_lay_the_last_level` сверяет значение со сглаженным уровнем и конечность. |
| Σ коэффициентов = 1 при любом blur | ✅ | Свёртка виртуальных уровней 8..14 в L7 в `level_weight` (CPU) и `weight(7,k)` (GPU) — совпадают; тест `weights_always_sum_to_one` на 5 значениях blur. |
| Tent-веса CPU ↔ GPU | ✅ | CPU: `max(0, 1−|j−(k+shift)|)`; GPU: `tent(j−k) = max(0, 1−|shift−(j−k)|)` — идентично, включая свёртку j=7..14. |
| Декод нормалей | ✅ | CPU: `(2r−1)−(2l−1)`; GPU: `(r−l)·2` — алгебраически одно и то же, комментарий в GPU это объясняет. |
| `r_eff = radius·(1+k·blur·7)` | ✅ | Обе стороны читают `PAINT_LAYERS_CURVATURE_MICRO_BLUR_GROWTH` из одного заголовка; тест `curvature_parity_over_the_micro_details` сверяет рост радиуса на blur 0/1. |
| Отсутствие уровней → fallback L0 | ✅ | CPU: `level == nullptr → levels[0]`; GPU: `levels[i+1] = red`; тест `curvature_cpu_missing_levels_fall_back_to_the_atlas`. |
| Отсутствие secondary → micro выключен | ⚠️ | При `secondary_slot->image == nullptr` — да, обе стороны. При **отсутствующем тайле** у существующего изображения — расходятся (A2, компромисс §7.5). |
| micro_intensity = 0 | ✅ | Результат одинаков (blend=0), но GPU исполняет ветку впустую (A3). |
| Отрицательные входы/NaN | ✅ | `bands` при w>1 может выйти из 0..1 — обе стороны клампят на следующих шагах (Mode max/abs; levels tail clamp; GPU contrast — явные Max/Min узлы). `blur` схемой ограничен 0..1, `radius` 0..0.1, `scale` 0..10. |
| Tiled/UDIM, non-tiled | ✅/⚠️ | Уровни повторяют набор тайлов (тест), CPU-копия — поименованно на тайл (тест), GPU — по целой части UV; **паритет на втором тайле не покрыт** (A5). Разные размеры тайлов ломают лестницу (A1). |
| Минимальный размер 4 | ✅ | `curvature_level_size = max(4, S>>i)`; тест `levels_halve_and_floor`. |
| Дефолты = прежнее поведение | ✅ | Веса 1, blur/balance/micro 0; `curvature_defaults_match_the_bake` проверяет равенство `paint_layer_generator_curvature_apply` до и после появления уровней. Старые файлы: параметров нет → дефолты по имени; уровней нет → L0. |
| Отсутствие атласа | ✅ | Describe отказывает строку, граф строит пустой фактор — «lays nothing» симметрично (`curvature_without_a_bake_lays_nothing`, CPU-маска-тест). |

## 7. Тесты

**Покрыто хорошо:**
- Чистая математика: 6 юнит-тестов на bands/balance/normals (включая сумму весов и монотонность blur).
- Лестница: размеры/флоор 4, идемпотентность, очистка, замена атласа, pixel_version, session uid, формат (internal/Non-Color/box-пиксели 128), тайлы, non-tiled, regen-до-хэша, отложенный purge с юзером графа.
- Бейк-путь: последовательность clear+ensure end-callback'а, включая rebacke того же разрешения.
- CPU-фактор: identity весов, balance, micro (вкл/выкл/нет secondary), fallback уровней.
- Копии атласов: поименованный тайл, инвалидация по pixel_version, session-кэш между проходами.
- Паритет: режимы/levels/bands×blur/balance/micro (включая r_eff)/float-атлас/дефолты/последний уровень/наличие уровней в topology hash/value-параметры/маска-элементы/отказ на маске-базе.
- Инварианты таблиц: spec↔schema↔registry, dup-kind static_assert.

**Не покрыто (конкретно):**
1. Паритет на втором UDIM-тайле строки (A5).
2. Ручное назначение атласа → лестница валидна (A12).
3. Не-квадратный атлас / тайлы разных размеров — поведение не запинено (A1): после правки нужен тест, что фиксирует политику (уровни или явный отказ).
4. Нет теста «граф держит юзер уровня и после regen purge освобождает» в интеграции (unit-путь `clear_defers_a_level_the_graph_still_reads` покрывает механику руками; acceptable).
5. GPU-путь с `micro_intensity=0` и запечёнными нормалями — нет теста, что ветка не влияет (паритет проходит, но не фиксирует стоимость A3).

Assertions осмысленные (арифметически выведенные ожидания, не «сам себя»); хрупких `EXPECT_FLOAT_EQ` на вычисленных суммах нет — используется `EXPECT_NEAR` с обоснованными допусками.

## 8. Документация

- **Design doc ↔ код, подтверждено:** порядок обработки (§5.1), формула tent/свёртки (§5.3), value-параметры включая micro (§5.5), «уровни — derived, пересборка по ключу (uid+pixel_version)» (§5.6), ленивая догенерация в regen до root hash (§5.6/plan Task 4), secondary=NORMAL_WORLD без поля векторности (§5.4 — `paint_layer_mesh_map_is_scalar` отвечает через классификацию бейка, как и обещано).
- **Расхождения/устаревшее:**
  1. `BKE_mesh_maps.hh` — комментарий `valid()` «Says nothing about their pixels» прямо противоречит реализации (A6).
  2. Design doc не обновлён по фактическим решениям Task 8 в двух местах: механизм отложенного освобождения (`PendingLevelFree`/`BKE_mesh_maps_curvature_levels_purge`) и ключевой describe-путь (`key_get` без копирования пикселей, secondary копируется только при `micro_intensity > 0`). Task 8 прямо требовал «отметить фактические решения» — эти два не отмечены.
  3. Формулировка компромисса §7.1 «не пакуются в файл» неточна (A9: ID-блоки пишутся, пиксели — нет).
  4. Мелочь: комментарий DNA говорит «The user count follows #image» — верно, но стоило бы добавить цену смены `[7]` (A10).

## 9. Приоритизированный roadmap

**P0 — до merge (всё S):**
1. A6: переписать комментарий `BKE_mesh_maps_curvature_levels_valid` (S).
2. A2: принять решение о семантике отсутствующего тайла нормалей: либо выровнять CPU (micro=0.5 при нечитаемом тайле, S), либо явно записать расхождение в design doc §5.4 как принятое. Рекомендация — выровнять: это cheaper и возвращает автоматический паритет.
3. A1 (диагностическая часть): хотя бы одноразовое сообщение при отказе ensure, чтобы отказ не был полностью тихим; полная per-axis-правка — P1.
4. Дополнить design doc двумя фактическими решениями из §8.2.

**P1 — следующий шаг:**
1. A5: parity-тест на втором UDIM-тайле (S).
2. A3: «micro включён» как shape-параметр — убрать фоновые 4 чтения на пиксель (S/M).
3. A1 (полная): per-axis halving и per-tile размеры (M).
4. A12: тест ручного назначения (S).

**P2 — потом:**
1. A7: memoize tent-узлы → −~400 узлов на строку (M).
2. A8: построение лестницы в job (M).
3. A4: ключи уровней без acquire в describe_only (M).
4. A9: исключение уровней из записи файла (S, опционально).

**Оценка компромиссов §7:**
1. Derived-уровни с пересборкой по (uid, pixel_version) — **приемлемо**: ключи покрыты тестами с обеих сторон; цена — A9 (мелкая).
2. ~700 Math-узлов — **приемлемо**: строятся один раз, слайдеры интерактивны; A7 — лёгкая будущая оптимизация.
3. 7 acquire на describe — **приемлемо** для текущих размеров; A4 — масштабируемость.
4. «Всё или ничего» — **приемлемо**, но усиливается A1 (тихий отказ на не-квадратных/разно-тайловых атласах).
5. GPU-ветка при нечитаемом тайле нормалей — **проблематично** (единственный из шести): расходится с CPU видимо; рекомендация — выровнять в P0.
6. `micro_intensity` как value-параметр — **приемлемо**, но A3 даёт лучший вариант (shape-toggle + value-intensity) без потери интерактивности.

## 10. Приложение

**Проверенные файлы (полностью или по diff):**
`docs/superpowers/specs/2026-12-01-curvature-generator-multiscale-design.md`, `docs/superpowers/plans/2026-12-01-curvature-generator-multiscale.md`, `BKE_paint_layers.hh`, `BKE_paint_layers_generator_registry.hh`, `BKE_paint_material_composite.hh`, `BKE_mesh_maps.hh`, `DNA_material_types.h`, `intern/material.cc`, `intern/mesh_maps/mesh_maps.cc`, `intern/mesh_maps/mesh_maps_bake.cc`, `intern/mesh_maps/mesh_maps_curvature_levels.cc` (целиком), `intern/paint_layers/paint_layers_kind.hh`, `paint_layers_kind_generators.cc`, `paint_layers_generator.cc`, `paint_layers_composite.cc`, `paint_layers_generate_build_generator.cc`, `paint_layers_generate_build_intern.hh`, `paint_layers_generate_topology.cc`, `paint_layers_generate_regen.cc`, `intern/paint_material_composite_generator.cc`, `editors/object/mesh_map/mesh_map_bake.cc`, `scripts/startup/bl_ui/properties_material.py`, `intern/mesh_maps/tests/mesh_maps_curvature_levels_test.cc` (целиком), `intern/paint_layers/tests/paint_layers_curvature_levels_test.cc` (целиком), `intern/mesh_maps/tests/mesh_maps_bake_test.cc`, `intern/paint_layers/tests/paint_layers_composite_mesh_map_test.cc`, `intern/paint_layers/tests/paint_layers_graph_eval_generator_test.cc`, `CMakeLists.txt`. Дополнительно по ходу проверок: `paint_layers_generate_build_chain.cc` (`image_map_node_add`), `paint_layers_target.cc` (internal-карты), `mesh_map_bake.cc:2500-2544` (оператор `material_index`).

**Что не проверялось и почему:**
- Компиляция, линковка, запуск тестов — по ТЗ сборку выполняет человек. Команды для запуска: `ninja blender_test`, фильтры `--gtest_filter=PaintLayersCurvatureLevelsTest.*:MeshMapsCurvatureLevelsTest.*:Curvature*` (см. имена TEST_F выше).
- Рантайм-поведение GPU: точное значение, которое Image Texture возвращает для отсутствующего UDIM-тайла (гипотеза «чёрный» в A2 — Confidence: medium).
- Поведение generated-изображений в writefile на уровне блоков (A9 — Confidence: medium).
- Посторонние незакоммиченные изменения в тех же файлах (вне §3.1/§3.2) — вне объёма; замечено, что diff содержит и до-фичевые правки (например, базовый Curvature-генератор целиком, `paint_layers_runtime.cc` в CMake), они не ревьюились и на выводы не влияют.

**Допущения и открытые вопросы:**
1. A2: если GPU для отсутствующего тайла отдаёт не чёрный, а что-то иное — расхождение всё равно есть (CPU пропускает ветку, GPU читает), меняется только знак/величина.
2. A8: оценка hitch (~сотни мс на 4096²) — из стоимости full-tile float read + box; измерения не проводились.
3. Вопрос владельцу: нужна ли поддержка не-квадратных атласов в принципе (бейк их не создаёт, но RNA-слот принимает)?

---

## 11. Проверка находок и исправления (2026-12-02)

Проверка выполнена по актуальному рабочему дереву, а не по номерам строк отчёта: символы найдены
заново, цепочки вызовов перечитаны. Сборка и тесты не запускались (по ТЗ их запускает человек).

### 11.1 Статусы

| ID | Статус | Что сделано / почему |
|----|--------|----------------------|
| A1 | Confirmed / Fixed (диагностика; per-axis — deferred) | Подтверждено: `level_build` отказывает не-квадратному атласу, тайлы пишутся размером базового, `valid()` требует квадрат; `ensure` молча возвращал false. Добавлена preflight-проверка (`mesh_maps_curvature_levels.cc`): не-квадратный атлас и тайлы разных размеров очищают лестницу, пишут один `CLOG_WARN` на версию атласа (`session_uid` + `pixel_version`) и не запускают сборку. Полная поддержка per-axis/per-tile размеров не делалась — это M-рефакторинг и продуктовое решение. |
| A2 | Confirmed / Fixed | Подтверждено: CPU пропускал micro при пустой копии тайла, GPU строил ветку по наличию изображения. Уточнение: GPU для отсутствующего тайла отдаёт sentinel (1,0,1), а не чёрный (`node_tex_tile_linear`), но центральные разности всё равно нулевые, поэтому micro = 0.5. В payload добавлен `mesh_map_atlas_secondary_missing_tile`; describe выставляет его для существующего атласа с нечитаемым тайлом; CPU теперь смешивает нейтральный 0.5, флаг входит в hash. Семантика отмечена в design doc §5.4. |
| A3 | Confirmed / Deferred | Ветка по-прежнему строится по `secondary_slot->image`, а не по интенсивности. Перенос в shape-параметр меняет контракт интерактивности и требует rebuild-теста; не трогалось. |
| A4 | Confirmed / Deferred | `describe_only` по-прежнему делает acquire на атлас, 7 уровней и secondary. Это P2-оптимизация ключей, требует бенчмарка. |
| A5 | Confirmed / Fixed (тест) | Добавлен `PaintLayersGraphEvalTest.curvature_parity_over_a_second_udim_tile`: двух-тайловый атлас (1001 — константа, 1002 — градиент), паритет в обоих тайлах при blur 0.5 и выключенных Sharp/Fine, чтобы читались и уровни. В интерпретатор добавлен UV-сдвиг тайла. |
| A6 | Confirmed / Fixed | Комментарий `BKE_mesh_maps_curvature_levels_valid` переписан: проверяются размеры, формат/тайлинг/набор тайлов и происхождение пикселей (session uid + pixel version). |
| A7 | Confirmed / Deferred | Дублирование tent-узлов осталось; мемоизация — P2 и меняет построение графа. |
| A8 | Confirmed / Deferred | Синхронное построение лестницы на главном потоке осталось; job-ификация — отдельная работа. |
| A9 | Confirmed (компромисс) / Deferred | ID-блоки уровней по-прежнему пишутся в .blend и пересобираются на load; это конвенция internal-карт форка. Исключение из записи — опционально. |
| A10 | Confirmed / Fixed (комментарий) | В DNA-комментарий добавлено, что `[7]` — вынужденный литерал (DNA не берёт C++-константу), а смена числа уровней требует версионирования и обновления `sizeof`-пина в `mesh_maps_bake.cc`. Runtime-природа ключей уже описана соседним комментарием. |
| A11 | Confirmed / Deferred | `G_MAIN` в `BKE_mesh_maps_slot_*` оставлен: это существующая конвенция форка (`BKE_paint_layers_generator_map_image_set` тоже читает `G_MAIN`). |
| A12 | Confirmed / Fixed (тест) | В `generator_map_image_assignment_creates_the_slot_and_lays` добавлен `EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot))` после ручного назначения. |

### 11.2 Изменённые файлы и тесты

Код:

- `source/blender/blenkernel/BKE_mesh_maps.hh` — комментарий `valid()` (A6).
- `source/blender/blenkernel/BKE_paint_material_composite.hh` — поле `mesh_map_atlas_secondary_missing_tile` и его копирование/перемещение (A2).
- `source/blender/blenkernel/intern/mesh_maps/mesh_maps_curvature_levels.cc` — preflight размеров, одноразовый `CLOG_WARN`, отказ без попытки построения (A1).
- `source/blender/blenkernel/intern/paint_layers/paint_layers_composite.cc` — выставление флага missing-tile в describe и describe_only (A2).
- `source/blender/blenkernel/intern/paint_material_composite_generator.cc` — нейтральный micro при отсутствующем тайле и флаг в hash (A2).
- `source/blender/makesdna/DNA_material_types.h` — комментарий о цене смены `[7]` (A10).
- `docs/superpowers/specs/2026-12-01-curvature-generator-multiscale-design.md` — §5.4, зафиксирована семантика частично запечённого UDIM (A2).

Тесты:

- `.../mesh_maps/tests/mesh_maps_curvature_levels_test.cc`:
  - `levels_refuse_a_non_square_atlas` — политика явного отказа и отсутствие лестницы;
  - `levels_refuse_tiles_of_different_sizes` — отказ при разных размерах тайлов.
- `.../paint_layers/tests/paint_layers_graph_eval_generator_test.cc`:
  - `curvature_parity_over_a_second_udim_tile` — CPU/GPU-паритет на 1002 (A5);
  - `curvature_missing_normal_tile_blends_the_neutral_half` — CPU/GPU-паритет и явная формула `lerp(c, 0.5, intensity)` для отсутствующего тайла нормалей (A2);
  - обновлён `generator_map_image_assignment_creates_the_slot_and_lays` — проверка `levels_valid` (A12).
- `.../paint_layers/tests/paint_layers_graph_eval_test_fixture.hh` — UV-сдвиг тайла для графа и sentinel отсутствующего тайла (A5/A2).

### 11.3 Что осталось (deferred) и почему

- **A1 (полная поддержка per-axis и per-tile размеров).** Дизайн и бейк создают квадратные атласы с
  одинаковыми тайлами; текущее поведение — явный отказ с сообщением и fallback на L0. Поддержка
  разных размеров — продуктовое решение и заметная правка `level_build`/`valid`/формата уровней.
- **A3, A4, A7, A8.** Производительность/отзывчивость: исправления требуют отдельного
  rebuild-контракта (A3), бенчмарка ключей (A4), перестройки tent-подграфа (A7) или job-а (A8).
  В рамках исправления подтверждённых багов не делались, чтобы не менять семантику формул и
  жизненный цикл графа.
- **A9, A11.** Осознанные конвенции форка: internal-карты пишутся как ID-блоки, BKE читает
  `G_MAIN` в путях RNA/операторов. Зафиксировано, код не менялся.

### 11.4 Уточнение к A2

Гипотеза ревью «отсутствующий тайл читается как чёрный» неточна: фактический GPU-путь
`node_tex_tile_linear` возвращает sentinel `(1, 0, 1, 1)`. На вывод это не влияет: все четыре tap-а
получают один и тот же sentinel, `du = dv = 0`, micro = 0.5. Проверка проведена по
`source/blender/gpu/shaders/material/gpu_shader_material_tex_image.glsl` и
`source/blender/gpu/shaders/common/gpu_shader_tiled_image_lookup_lib.glsl`.
