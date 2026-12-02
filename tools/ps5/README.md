# PS5 build (PPSA42069)

Homebrew for a jailbroken PS5, on the payload SDK and PS5_Vulkan's RADV.
The program is built from YOUR disc's code and is for your own console only.

## Install

1. Copy `PPSA42069/` to the console (where your loader expects titles).
2. Put both disc images (.iso or .gcm, any names) in `PPSA42069/twin-snakes/`.
   The disc number is read from each image.
3. Start it. `twin-snakes/log.txt` has the run's output (or
   `/data/twin-snakes/log.txt` if the title folder is read-only, as for an
   installed package); saves are `saves/slot_a.raw` beside it.

`twin-snakes/env.txt` takes optional `KEY=VALUE` lines: `PS5_REFRESH=120`,
any `MGS_*` switch the host reads.

## Building

```
export LLVM_CONFIG=/usr/bin/llvm-config-18     # the SDK's clang must be 18
SDK=~/ps5ws/PS5_VulkanTemplate/.deps/native/ps5-payload-sdk
# SDL3 3.4.14 with the PS5 drivers (src/video|audio|joystick/ps5, patch in
# tools/ps5/sdl3-ps5.patch), static, installed to $SDL:
cmake -S SDL3 -B SDL3/build-ps5 -G Ninja -DCMAKE_TOOLCHAIN_FILE=$SDK/toolchain/prospero.cmake \
  -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_UNIX_CONSOLE_BUILD=ON -DSDL_VULKAN=ON -DSDL_GPU=ON \
  -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_KMSDRM=OFF -DSDL_OPENGL=OFF -DSDL_OPENGLES=OFF \
  -DSDL_HIDAPI=OFF -DSDL_DBUS=OFF -DSDL_IBUS=OFF -DSDL_LIBUDEV=OFF -DHAVE_GETRESUID=0 -DHAVE_GETRESGID=0
# host + runtime (the CMake link fails; that's expected):
cmake -S . -B build/ps5 -G Ninja -DCMAKE_TOOLCHAIN_FILE=$SDK/toolchain/prospero.cmake \
  -DSDL3_DIR=$SDL/lib/cmake/SDL3 -DMGS_PREBUILT_SHADERS=<dir with gx.vert.inc, gx.frag.inc, gxtev.frag.inc>
ninja -C build/ps5 -k 0 twin-snakes
# the module's own sources, against ./gen-usa.sh output (x86-64-v3 objects):
cmake -S game/module -B build/ps5-module -G Ninja -DCMAKE_TOOLCHAIN_FILE=$SDK/toolchain/prospero.cmake \
  -DMGS_GAME_ID=GGSEA4 -DDOL_GENERATED=... -DREL_GENERATED=... -DDOL_FILE=... -DREL_FILE=... \
  -DGXRUNTIME_DIR=... -DREL_BASE=0x7F008000 "-DCMAKE_C_ARCHIVE_CREATE=<CMAKE_AR> qcT <TARGET> <LINK_FLAGS> <OBJECTS>"
ninja -C build/ps5-module -k 0
tools/ps5/link-ps5.sh build/ps5 build/ps5-module $SDL ~/ps5ws/PS5_Vulkan $SDK
# -> build/ps5/dist/PPSA42069/
```
