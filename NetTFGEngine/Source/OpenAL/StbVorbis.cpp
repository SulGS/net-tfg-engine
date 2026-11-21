// stb_vorbis compiled on its own: its implementation defines macros (C, L, R, malloc, CHECK...) that would leak into
// whatever followed it. AudioSystem.hpp includes the declarations only (STB_VORBIS_HEADER_ONLY).
#include "stb_vorbis.c"
