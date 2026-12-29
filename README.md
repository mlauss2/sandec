Single-file A/V decoder library for LucasArts SAN/SMUSH movie files,
with an SDL3-based player application to demonstrate library use.

There's an experimental WASM/emscripten port in the "emscripten" branch,
Give it a try at   https://mlauss2.github.io/sandec/

# What works:
- Linux/Unix.
  - Windows untested, but should build.
- Can successfully parse and decode all .ANM, .SAN, .SNM and .NUT files from the following LucasArts games:
  - Outlaws
  - Curse of Monkey Island
    - Text rendering is not implemented, which is most noticeable in the intro file.
  - Shadows of the Empire
  - Mysteries of the Sith
  - Full Throttle
  - The Dig
  - Rebel Assault II
  - Rebel Assault I (DOS, 3DO and SEGA-CD versions)
  - Star Wars: Making Magic
  - Droidworks
  - X-Wing Alliance
  - Indiana Jones and the Infernal Machine
  - Grim Fandango
  - Force Commander (need Zlib or unpack the .znm files)
  - Mortimer and the Riddles of the Medallion
- player keyboard controls:
  - space to pause/unpause
  - f     to toggle fullscreen/windowed
  - n     to play next video in list
  - .     to advance by 1 frame and pause
  - q     to quit
  - l     to toggle ANIMv1 (RA1) viewport size: Most videos have 320x200 content, but some gameplay videos have content on the full 384x242 buffer.
  - number keys 1-8 to display the original/double/triple/... width preserving aspect ratio
  - i  to toggle frame interpolation on/off.
  - s  to cycle between SDL3 texture smoothing (off/pixelized and smoothed).
  - g  to toggle pixel grid overlay on/off.
  - G  to cycle grid color (green/red/blue/white/black atm).
  - h  to cycle the pixel corner to draw the grid over (bottom-right default).
  - u  to cycle statusbar output in a right corner (frame curr/max, decode/rendertimes, flags, ...)
  - U  to cacle statusbar color.
  - z  to cycle statusbar corner (top-right or bottom right)
  - d  to enable debug data output from decoder.
  - D  to cycle debug output color.
  - c  to cycle shader application.
  - C  to reload all shader files from disk (i.e. when live-editing them).

- tested on AMD64, ARM64, MIPS32el.
  - BE targets are untested, there are probably issues with the audio format and palette.

# Build:
- for library:
  - C23 aware compiler. If not, delete the "static_assert()".
- for Player:
  - Have SDL3 3.4+
  - optional: have Zlib
  - optional: have shaderc (shared lib)
  - run "make" with the following options:
    - SANDEC_DEBUG=1	enable per-frame information from the decoder.
    - SHADERC=1		enable shader support.
    - ZLIB=1		enable Zlib support (for e.g. Force Commander .ZNM files, or any  gzip-compressed anm/san/sad file).
    - DEBUG=1		build with debugging-friendly cflags
    - EMSCRIPTEN=1	build WASM player (no SHADERC support yet) instead of desktop app.
    - make targets:
      - help		option list
      - pgo		make a PGO build (GCC, clang), need test corpus in vids/ subdirectory (.anm, .san, .sad files)
      - perfcomp	makes a performance comparison between vanilla and PGO builds (Linux only, uses "perf", tested on x86 only).

# Use:
- sanplay [-f] [-v] [-s] [-[0..3]] [-m] [-C shader.glsl] [-C shader2.glsl ...] <file1.san/anm> [file2.san] [file3.san]...
  - -f: start fullscreen
  - -v: be verbose
  - -s: no audio (silent)
  - -1: fast decode+render mode (benchmark decoding+rendering).
  - -2: benchmark decode (just decode as fast as possible, no display/rendering).
  - -3: pause after displaying first frame.
  - -m: Mortimer mode, use for Video of "Mortimer and the Riddles of the Medallion" when autodetection of the dimensions fails.
  - -C: add a shader (a glsl file organized for SDL-GPU layout) to the shader stack.

# Notes
- Frame interpolation/framerate doubling
  It is now possible for all .ANM/.SAN files to double the framerate by using frame interpolation.  The videos are smoother/less choppy on pans, but this also generates visible ghosting, so it is disabled by default.
- Shader support
  - Vulkan/SPIR-V only, glsl shaders for SDL3 GPU SPIRV binding guidelines.
  - Single-pass shaders only, but up to 8 can be stacked.
  - The "shaderc" shared library (not the static .a) is required to compile the shader to SPIR-V.
  - The shader file needs to be glsl, and also adhere to the SDL3 SPIR-V bindings guidelines (https://wiki.libsdl.org/SDL3/SDL_CreateGPUShader)
  - the "crt-lottes-sdl3gpu.glsl" example shader is a conversion of the Libretro crt-lottes.glsl implementation).
- The following Tags won't be implemented:
  - TEXT: maybe later; this requires a lot of additional infrastructure to fully support, esp. font loading/parsing/fontstore handling (since some texts have commands to switch to another font, ...) which doesn't belong here.
  - LOAD: preload bits of another ANM/SAN, used in RA1/2 for branchpoints (i.e. fly left for easy, stay right for hard).
  - VMSK: basically FADE for RA2+; it's in the RA2 code but never encountered in any SAN file.
  - GAME/GAM2: RA1 game progress feedback.
  - RAW!/SBL /SBL2/Crea: Raw PCM/VOC file support, it's in the code but not used in any ANM/SAN file.
- WebAssembly/Emscripten port:
  - no shader support yet, looking into it.
  - no PiP, might not be possible.
  - fullscreen / scale-mode might be wonky, and dependent on browser window size.
  - not all of the SDL3 texture smoothing modes might work.
  - not all of the "desktop" app features might ever work.

20261229
