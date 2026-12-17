# rpy2vnds: Ren'Py to VNDS converter (prototype)

**English** · [Русский](#русский)

Converts a Ren'Py game into a VNDS novel folder that VN3DS plays. The converter lives in
`source/core/renpy_*.cpp`, so the same code can later run on the 3DS as a one-time import.

```
make
./rpy2vnds "path/to/Some Game" out/SomeGame       # the folder that holds game/, or game/ itself
./rpy2vnds --list game/archive.rpa                # files inside an .rpa
./rpy2vnds --dump game/script.rpyc 5              # first statements of a compiled script
tests/run.sh                                      # synthetic game -> .rpa -> .scr -> headless run
```

Pictures are scaled so the game fits 400x240 (backgrounds become JPEG, sprites PNG); use
`--size WxH` for another size or `--full-size` to keep them. Copy the output folder to
`sdmc:/vnds/novels/`. `renpy_import.txt` in it lists everything that was skipped or approximated.

**Reads:** `.rpa` archives (RPA-2.0, 3.0, 3.2), `.rpy` source scripts (own parser, used when there is no `.rpyc`), compiled `.rpyc` scripts (both the RPC2 and the older single-blob format; tested on Ren'Py 8.2 output), loose files.

**Converts:** dialogue and characters (`Character(...)`, say attributes), `scene` / `show` / `hide`
with `left` / `right` / `center` positions, `with` transitions as fades, `play` / `stop` / `queue`,
`voice`, `pause`, `menu` (with nested blocks), `jump`, `call` / `return` (8 levels deep),
`if` / `elif` / `else` and `while` with `and` / `or` / `not` conditions, `$ x = ...` / `+=` / `-=`,
`define` / `default` of simple values, `persistent.*` as global variables, `[var]` in text.

**Not yet:** `screen` and Python logic, ATL animations, layered images.

## Русский

Конвертирует игру на Ren'Py в папку новеллы VNDS, которую открывает VN3DS. Сам конвертер лежит в
`source/core/renpy_*.cpp`, чтобы потом тот же код работал на 3DS как разовый импорт.

Команды те же, что выше. Картинки уменьшаются так, чтобы игра влезла в 400x240 (фоны в JPEG,
спрайты в PNG). Другой размер задаёт `--size WxH`, а `--full-size` оставляет исходный. Готовую папку копируйте в `sdmc:/vnds/novels/`. В ней же
`renpy_import.txt` со списком всего, что пропущено или упрощено.

**Читает:** архивы `.rpa` (RPA-2.0, 3.0, 3.2), исходники `.rpy` (свой парсер, если нет `.rpyc`), скомпилированные `.rpyc` (формат RPC2 и старый, проверено на файлах Ren'Py 8.2), обычные файлы.

**Переводит:** реплики и персонажей, `scene` / `show` / `hide` с позициями `left` / `right` / `center`,
переходы `with` как затемнения, музыку и звуки, `pause`, `menu`, `jump`, `call` / `return`,
`if` / `elif` / `else` и `while` с `and` / `or` / `not`, простые `$`-присваивания, `define` / `default`,
`persistent.*`, подстановку `[var]` в тексте.

**Пока нет:** экранов `screen` и логики на Python, анимаций ATL,
слоёных спрайтов.
