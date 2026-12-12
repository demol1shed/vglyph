#include "vglyph/version.hpp"

// Set from PROJECT_VERSION in CMakeLists.txt, the single source of the version.
#ifndef VGLYPH_VERSION
#error "VGLYPH_VERSION must be defined by the build"
#endif

namespace vglyph {

const char* version_string() noexcept { return VGLYPH_VERSION; }

}  // namespace vglyph
