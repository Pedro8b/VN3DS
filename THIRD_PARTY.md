# Third-party components

| Component | Where | License |
|---|---|---|
| [FAAD2](https://github.com/knik0/faad2) 2.11.1 (AAC decoder) | `source/third_party/faad2/` | GPL‑2.0‑or‑later (see `COPYING` there) |
| [WavPack](https://github.com/dbry/WavPack) (decoder) | `source/third_party/wavpack/` | BSD‑3‑Clause (see `COPYING` there) |
| [pl_mpeg](https://github.com/phoboslab/pl_mpeg) | `source/third_party/pl_mpeg/` | MIT |
| [libvpx](https://chromium.googlesource.com/webm/libvpx) 1.15.0 (VP8/VP9 decoder subset, for converting Ren'Py videos) | `source/third_party/libvpx/` | BSD‑3‑Clause (see `LICENSE` and `PATENTS` there) |
| [jo_mpeg](https://www.jonolick.com/code) 1.02 (MPEG-1 encoder, adapted to YUV input) | `source/third_party/jo_mpeg/` | public domain |
| [stb_image, stb_image_write, stb_truetype](https://github.com/nothings/stb) | `source/third_party/stb_*.h` | MIT or public domain |
| [dr_mp3, dr_wav, dr_flac](https://github.com/mackron/dr_libs) | `source/third_party/dr_*.h` | MIT‑0 or public domain |
| [libwebp](https://chromium.googlesource.com/webm/libwebp) 1.5.0 (decoder only) | `source/third_party/libwebp/` | BSD‑3‑Clause (see `COPYING` and `PATENTS` there) |
| [Tremor](https://gitlab.xiph.org/xiph/tremor) (libvorbisidec), libogg | devkitPro portlibs, linked | BSD‑3‑Clause |
| [libopus, opusfile](https://opus-codec.org/) | devkitPro portlibs, linked | BSD‑3‑Clause |
| [Lua 5.1](https://www.lua.org/) | devkitPro portlibs, linked | MIT |
| [zlib](https://zlib.net/) | devkitPro portlibs, linked | zlib |
| [libctru, citro3d, citro2d](https://github.com/devkitPro) | devkitPro, linked | zlib |
| [DejaVu Sans](https://dejavu-fonts.github.io/) | `romfs/font.ttf` | Bitstream Vera / DejaVu license (see `romfs/font-LICENSE.txt`) |

Because FAAD2 is GPL, VN3DS as a whole is distributed under the GNU GPL v3 (see `LICENSE`).
