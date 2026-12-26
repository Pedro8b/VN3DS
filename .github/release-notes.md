VN3DS 1.1.0 can import **Ren'Py games** on the console itself and play **videos**.

### Downloads
- **`VN3DS.cia`**: install with FBI, over 1.0.0 if you have it; it appears on the HOME Menu.
- **`VN3DS.3dsx`**: copy to `sdmc:/3ds/` (replace the old file) and run from the Homebrew Launcher.

Put novels in `sdmc:/vnds/novels/`. Sound needs `sdmc:/3ds/dspfirm.cdc` (run [DSP1](https://github.com/zoogie/DSP1) once).

### New
- **Ren'Py import.** Copy an unpacked Ren'Py game to the novels folder and pick it in the list. It is converted once and then opens like any other novel. Dialogue, sprites, backgrounds, music, sounds, voice, menus, variables, simple Python and screens with buttons carry over. Complex Python, minigames, layered images and Live2D don't; `renpy_import.txt` in the converted folder lists what was skipped or simplified. [How to import](https://github.com/Pedro8b/VN3DS/blob/main/README.md#-renpy-games)
- **Videos.** WebM videos of a Ren'Py game can be kept as videos, turned into still frames, or skipped. Full conversion is slow on the console: a game with 33 seconds of 1080p video took about 20 minutes on an Old 3DS. The PC converter [`tools/rpy2vnds`](https://github.com/Pedro8b/VN3DS/blob/main/tools/rpy2vnds/README.md) is much faster (build it from source).
- **Choices in Higurashi scripts** (`Select`). They are stored in saves, so loading keeps the branch you picked.
- **Ogg Opus** sound and **WebP** pictures.
- `video` and `beep` (voice beeps) commands for VNDS scripts.

### Fixed
- Zipped novels no longer run out of memory when switching between long songs.
- Pictures taller or wider than 1024 pixels keep their proportions.

Ren'Py import and video were tested on an Old 3DS, not yet on other models. If a game doesn't convert well, open an [issue](https://github.com/Pedro8b/VN3DS/issues) and attach its `renpy_import.txt`.

---
**RU:** VN3DS 1.1.0 умеет импортировать **игры на Ren'Py** прямо на консоли и показывать **видео**.

- **Импорт Ren'Py.** Скопируй распакованную игру в папку новелл и выбери её в списке: она один раз сконвертируется и дальше открывается как обычная новелла. Сложный Python, мини-игры, layered images и Live2D не переносятся. [Как импортировать](https://github.com/Pedro8b/VN3DS/blob/main/README.ru.md#-игры-на-renpy)
- **Видео** из Ren'Py-игр (WebM): целиком, кадрами или без них. Полная конвертация на консоли долгая: 33 секунды 1080p на Old 3DS заняли около 20 минут.
- **Выборы в скриптах Higurashi** (`Select`), они сохраняются вместе с игрой.
- Звук **Ogg Opus**, картинки **WebP**, команды `video` и `beep` для скриптов VNDS.
- Исправлено: новеллам в zip теперь хватает памяти при смене длинных треков; картинки больше 1024 пикселей не искажаются.

Импорт и видео проверены на Old 3DS, на других моделях пока нет. `VN3DS.cia` ставится поверх 1.0.0.
