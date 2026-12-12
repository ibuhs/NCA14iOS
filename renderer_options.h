// Metal renderer options NCAA Football 14 uses on every host.
#pragma once

#include <cstdlib>
#include <string>

namespace ncaa14 {

// Each new shader is compiled before its first draw rather than in the background, so a draw is
// never skipped or sent through the renderer's vertex-only placeholder while its shader builds:
// no black flashes or wrong colours the first time a stadium, team or effect appears.
// The cost is a pause the first time an unrecorded shader is drawn.
//
// Everything already in the shader store (shaders and pipelines recorded in earlier sessions, or
// shipped with the app) is rebuilt before the first draw instead, on all the compile threads, so
// recorded menus and matches have no first-use pauses at all; the app shows the progress meanwhile.
//
// Call before the app initializes, so the driver sees it; options already in REX_METAL_OPTIONS
// are kept and come after, so they can override these.
inline void PreferSynchronousShaderCompilation() {
  std::string options =
      "--async_shader_compilation=false --metal_prebuild_stored_pipelines=true";
  if (const char* given = std::getenv("REX_METAL_OPTIONS"); given && *given) {
    options += std::string(" ") + given;
  }
  setenv("REX_METAL_OPTIONS", options.c_str(), 1);
}

}  // namespace ncaa14
