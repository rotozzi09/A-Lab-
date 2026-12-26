/*
 * Ogg Vorbis decoder compilation unit for SF3 support.
 * Links stb_vorbis.c fetched via CMake FetchContent (https://github.com/nothings/stb.git).
 */

#if defined(NORD_HAS_STB_VORBIS) && NORD_HAS_STB_VORBIS

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wshadow"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4244 4245 4267 4456 4457 4701 4702 4706)
#endif

#include "stb_vorbis.c"

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

#endif /* NORD_HAS_STB_VORBIS */
