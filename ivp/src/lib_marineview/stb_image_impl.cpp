// Compiles the stb_image.h (vendored, public domain) implementation
// exactly once for lib_marineview. See stb_image.h for the interface
// used by WebTileEngine to decode downloaded map tile images.

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "stb_image.h"
