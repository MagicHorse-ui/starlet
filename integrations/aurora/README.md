# Aurora bridge

`starlet_backend/` is the bridge: it decodes Aurora's GX command stream into Starlet's renderer.
Two Aurora trees use it. Each has its own hooks patch and builds the bridge in place from
`AURORA_STARLET_DIR`, for its own stream:

| Aurora | Patch | GL context |
|---|---|---|
| encounter/aurora `5794daa` (WebGPU, Dawn stays linked) | `aurora-hooks-upstream.patch` | SDL-owned; a thread of the bridge owns it |
| encounter/aurora `5179721` (older upstream) | `aurora-hooks-upstream-5179721.patch` | as above |
| encounter/aurora `3227d76` (Dusklight's upstream pin) | `aurora-hooks-upstream-3227d76.patch` | as above |
| bmdhacks/aurora `3fbacee` (GLES fork) | `aurora-hooks-gles-fork.patch` | Aurora's render worker owns it |

The bridge tells the fork from upstream trees by its GL device (`lib/gl/gl_core.hpp`), which only the
fork has. Each optional command (`SET_TEX_IMG_PTR` `0x38`, `LOAD_DISP_COPY_SRC`
`0x3b`, `SET_DRAWS_BLOCKING`, readbacks, `CLEAR`) is compiled in when its macro exists, so `5179721`
(none of `0x38`, `0x3b`, `0x52`), `3227d76` (`0x38` is `REQUEST_DEPTH_SNAPSHOT`) and `5794daa` all build.
On upstream trees the bridge calls `aurora_bench_take_capture` and `aurora_bench_present` after drawing
each frame, if the game defines them (weak symbols), so bench tools can read the frame back.
`aurora_commands.hpp` lists every command id and payload size; the ids are `static_assert`ed
against the header, so a renumbered command fails the build.

Guide: [docs/Aurora-integration.md](../../docs/Aurora-integration.md).

## Upstream tree

```sh
git -C extern/aurora am "$PWD/extern/starlet/integrations/aurora/aurora-hooks-upstream.patch"
cmake -S . -B build -DAURORA_STARLET_DIR="$PWD/extern/starlet" -DSTARLET_HOST=OFF
```

Without `AURORA_STARLET_DIR` the hooks compile to nothing. With it, `AURORA_RENDERER=starlet`:

- creates the SDL3 window with `SDL_WINDOW_OPENGL` and OpenGL ES 3.1 attributes, and again without a
  stencil buffer if that fails;
- skips Dawn, `gfx::initialize`, the render worker and ImGui;
- draws RmlUi with the bridge's render interface when Aurora is built with `AURORA_ENABLE_RMLUI`;
- drains the GX FIFO on the calling thread into the bridge;
- presents each frame letterboxed 4:3 from the bridge's GL thread with `SDL_GL_SwapWindow`.

`AURORA_STARLET_VSYNC=1` sets swap interval 1; the default is 0.
`AURORA_STARLET_UI_EFFECTS=0` draws RmlUi as before effects existed: no offscreen layers, filters or clip masks.

The game needs `aurora_starlet_note_write` in its `DC*Range` functions (see the guide), except on
`3227d76`, whose patch reports them in Aurora.

## GLES fork

```sh
git -C extern/aurora apply "$PWD/extern/starlet/integrations/aurora/aurora-hooks-gles-fork.patch"
cmake -S . -B build -DAURORA_STARLET_DIR="$PWD/extern/starlet" -DSTARLET_HOST=OFF
```

The fork patch also routes `GXPeekZ` to the bridge's depth readback.

## Game-facing API

All patches add `AuroraConsoleEfb()` (`GXAurora.h`): true under `AURORA_RENDERER=starlet`. Game code
takes its console EFB and copy paths when it is true, and `aurora::gx::dl::optimize` returns nullopt.

Unsupported Aurora commands log through the issue log (`[starlet-issue]`). A stream the bridge cannot follow stops decoding for the run.
