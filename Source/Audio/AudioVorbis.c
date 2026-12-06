// stb_vorbis in its own translation unit, its single letter macros (L, C, R) stay here.
// only used by the audio bake step (.ogg -> .qoa), decoding from memory with a caller provided buffer.
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#include "Extern/stb/stb_vorbis.c"
