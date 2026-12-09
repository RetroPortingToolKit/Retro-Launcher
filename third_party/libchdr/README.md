# libchdr (vendored)

[libchdr](https://github.com/rtissera/libchdr) reads MAME CHD images. The
launcher uses it to read PS1 discs stored as `.chd` (`src/library/chd_reader.cpp`).

Source: commit `6cde5348eb118da3baf94f75a69577a005a484fd`, the commit psxrecomp
builds (`runtime/chd_dependency.cmake`, `third_party/deps.manifest`), so the
launcher and the generator decode a disc with the same code. Archive:
`https://github.com/rtissera/libchdr/archive/6cde5348eb118da3baf94f75a69577a005a484fd.tar.gz`,
SHA-256 `a222b1f1c842f988c2aad51e5f56ba94a423ed87ccab71f1abdb757caa7444f5`
(the archive psxrecomp vendors).

The files here are the archive's files, unmodified. Only what the build
compiles is kept: `unity.c`, `src/`, `include/`, and from `deps/` the decoders
`unity.c` includes (`lzma-25.01`, `miniz-3.1.1`, `zstd-1.5.7`). Left out: the
upstream CMake files, `tests/`, `.github/`, `cmake/`, the LZMA assembly, the
upstream README and CHANGELOG. This README and `deps/zstd-1.5.7/LICENSE` are the added files.

How it is built: `CMakeLists.txt` target `retcomm_chdr`, one translation unit
(`src/library/chdr_unity.c`) that includes `unity.c`, with
`WANT_RAW_DATA_SECTOR=1`, `WANT_SUBCODE=1`, `VERIFY_BLOCK_CRC=1` (the options
psxrecomp sets). Before it, `src/library/chdr_miniz_names.h` renames every
function libchdr's miniz exports to a `chdr_` name, so the launcher's own miniz
(`third_party/miniz`) stays the only one under `mz_*` names in any link.

## Licences

| Part | Licence | Text |
|---|---|---|
| libchdr | BSD-3-Clause | `LICENSE.txt` |
| LZMA SDK 25.01 (`deps/lzma-25.01`) | public domain | `deps/lzma-25.01/LICENSE` |
| miniz 3.1.1 (`deps/miniz-3.1.1`) | MIT | header of `deps/miniz-3.1.1/miniz.c` |
| Zstandard 1.5.7 decoder (`deps/zstd-1.5.7`) | BSD-3-Clause or GPLv2, at the user's choice; used here under BSD | `deps/zstd-1.5.7/LICENSE`, added: libchdr's archive does not carry it. Taken from `https://raw.githubusercontent.com/facebook/zstd/v1.5.7/LICENSE`, SHA-256 `7055266497633c9025b777c78eb7235af13922117480ed5c674677adc381c9d8` |
| dr_flac (`include/dr_libs/dr_flac.h`) | public domain (Unlicense) or MIT-0 | end of `dr_flac.h` |
