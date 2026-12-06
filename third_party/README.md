# Third-Party Single-Header Libraries

Vendored single-header libraries used so core subsystems (PNG I/O and audio
playback) have no build or runtime dependency on Raylib or external packages.

| File | Version / Commit | License | Used By |
| --- | --- | --- | --- |
| `stb_image.h` | v2.30 (`nothings/stb@f58f558c`) | Public Domain / MIT | `src/png_codec.c` (`STBI_ONLY_PNG`, `STB_IMAGE_STATIC`) |
| `stb_image_write.h` | v1.16 (`nothings/stb@f58f558c`) | Public Domain / MIT | `src/png_codec.c` (`STB_IMAGE_WRITE_STATIC`) |
| `miniaudio.h` | v0.11.21 (`mackron/miniaudio@0.11.21`) | Public Domain / MIT-0 | `src/audio.c` (`MA_API static`, device playback only) |
| `lua/` | v5.4.7 (`lua.org/ftp/lua-5.4.7.tar.gz`) | MIT | `src/programs.c` (embedded Lua 5.4 runtime via `onelua.c`) |

All three are compiled with internal (`static`) linkage so they cannot collide
with symbols exported by `libraylib` while the Raylib windowing backend is
still present.
