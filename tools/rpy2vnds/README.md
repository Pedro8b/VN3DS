# rpy2vnds: Ren'Py to VNDS converter (prototype)

**English** · [Русский](#русский)

Converts a Ren'Py game into a VNDS novel folder that VN3DS plays. The converter lives in
`source/core/renpy_*.cpp`, and the same code runs on the 3DS itself: copy the Ren'Py game folder
(the one that holds `game/`) to `sdmc:/vnds/novels/`, pick it in the VN3DS list and it is converted
once into `<name> (VN3DS)` next to it. If the game has videos, VN3DS asks whether to convert them fully
(slow on the console), as still frames (seconds) or not at all.

```
make
./rpy2vnds "path/to/Some Game" out/SomeGame       # the folder that holds game/, or game/ itself
./rpy2vnds --list game/archive.rpa                # files inside an .rpa
./rpy2vnds --dump game/script.rpyc 5              # first statements of a compiled script
tests/run.sh                                      # synthetic game -> .rpa -> .scr -> headless run
```

Pictures are scaled so the game fits 400x240 (backgrounds become JPEG, sprites PNG); use
`--size WxH` for another size or `--full-size` to keep them. Videos (`renpy.movie_cutscene`) are
transcoded with ffmpeg into `video/`: MPEG-1 400x240 at 24 fps plus the audio track (`--video full`,
the default), key frames as a slideshow (`--video stills`), or skipped (`--video none`, also when
ffmpeg is missing). `--video native` / `--video native-stills` use the built-in WebM (VP8/VP9 +
Opus/Vorbis) converter that the 3DS uses instead of ffmpeg. Character voice beeps (`callback=`) become the VN3DS `beep` command.
Copy the output folder to `sdmc:/vnds/novels/`. `renpy_import.txt` in it lists everything that was skipped or approximated.

**Reads:** `.rpa` archives (RPA-2.0, 3.0, 3.2), `.rpy` source scripts (own parser, used when there is no `.rpyc`), compiled `.rpyc` scripts (both the RPC2 and the older single-blob format; tested on Ren'Py 8.2 output), loose files.

**Converts:** dialogue and characters (`Character(...)`, say attributes, `[var]` in text),
`scene` / `show` / `hide` with Ren'Py's attribute matching, positions from `at` lists, `transform`
statements, `Transform(...)` and ATL blocks (where an animation ends, including `zoom`), `with`
transitions as fades, `play` / `stop` / `queue` / `voice`, `pause`, `menu`, `jump`, `call` / `return`
(8 levels deep), `if` / `elif` / `else` and `while`, `define` / `default`, `persistent.*` as globals,
Python blocks with assignments, `+` / `-` / `*` by a constant, `and` / `or` / `not` / `in`, `if` and
`while`, `renpy.random`, `renpy.seen_label`, `renpy.jump` / `call` / `say` / `pause`, and
`call screen` with buttons (each button becomes a choice, its `Jump` / `Call` / `Return` /
`SetVariable` actions run in that branch).

**Approximated:** animations become a still picture, `renpy.input` uses its default, screen
buttons inside `if` / `for` are flattened, `show screen` overlays are not shown.

**Not possible:** arbitrary Python (classes, functions, lists, string methods), screens with
custom logic (minigames, inventories), layered images, Live2D.

## Русский

Конвертирует игру на Ren'Py в папку новеллы VNDS, которую открывает VN3DS. Сам конвертер лежит в
`source/core/renpy_*.cpp`, и тот же код работает на самой 3DS: скопируйте папку игры Ren'Py (ту, где
лежит `game/`) в `sdmc:/vnds/novels/`, выберите её в списке VN3DS, и она один раз сконвертируется в
`<имя> (VN3DS)` рядом. Если в игре есть ролики, VN3DS спросит, перекодировать их полностью (на консоли
долго), стоп-кадрами (секунды) или пропустить.

Команды те же, что выше. Картинки уменьшаются так, чтобы игра влезла в 400x240 (фоны в JPEG,
спрайты в PNG). Другой размер задаёт `--size WxH`, а `--full-size` оставляет исходный. Ролики
(`renpy.movie_cutscene`) перекодируются через ffmpeg в папку `video/`: MPEG-1 400x240, 24 кадра/с и звук
(`--video full`, по умолчанию), ключевые кадры слайдшоу (`--video stills`) или пропускаются (`--video none`,
и когда ffmpeg нет). `--video native` / `--video native-stills` вместо ffmpeg используют встроенный
конвертер WebM (VP8/VP9 + Opus/Vorbis), тот же, что на 3DS. Бипы-голоса персонажей (`callback=`) становятся командой VN3DS `beep`. Готовую папку копируйте в `sdmc:/vnds/novels/`. В ней же
`renpy_import.txt` со списком всего, что пропущено или упрощено.

**Читает:** архивы `.rpa` (RPA-2.0, 3.0, 3.2), исходники `.rpy` (свой парсер, если нет `.rpyc`), скомпилированные `.rpyc` (формат RPC2 и старый, проверено на файлах Ren'Py 8.2), обычные файлы.

**Переводит:** реплики и персонажей, `scene` / `show` / `hide`, позиции из `at`, `transform`,
`Transform(...)` и ATL (конечная точка анимации, `zoom`), переходы `with`, музыку и звуки, `pause`,
`menu`, `jump`, `call` / `return`, `if` / `elif` / `else`, `while`, `define` / `default`, `persistent.*`,
блоки Python с присваиваниями, арифметикой, условиями и `renpy.*`-вызовами, и `call screen` с кнопками
(каждая кнопка становится вариантом выбора).

**Упрощает:** анимации становятся статичной картинкой, `renpy.input` берёт значение по умолчанию,
кнопки внутри `if` / `for` на экранах показываются все, оверлеи `show screen` не показываются.

**Невозможно:** произвольный Python (классы, функции, списки, методы строк), экраны со своей
логикой (мини-игры, инвентарь), слоёные спрайты, Live2D, видео.
