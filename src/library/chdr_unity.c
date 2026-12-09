/* libchdr and the decoders it bundles (LZMA, miniz, zstd, dr_flac), built as
 * one translation unit through libchdr's own unity.c, unmodified.
 *
 * The launcher links a second miniz (third_party/miniz, retcomm_miniz) for its
 * zip reading. chdr_miniz_names.h renames every function libchdr's miniz
 * exports to chdr_*, so the two copies never define the same symbol (no
 * duplicate mz_* in a link). libchdr's copy keeps the zlib-style API
 * (inflate*) its CHD zlib codecs call; the launcher's copy is built without it. */
#include "chdr_miniz_names.h"
#include "../../third_party/libchdr/unity.c"
