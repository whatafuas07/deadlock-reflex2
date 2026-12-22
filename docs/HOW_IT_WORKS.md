# How it works

This page explains how the mod brings NVIDIA Reflex 2 Frame Warp into Deadlock, and ends with [notes for Valve](#notes-for-valve). All numbers
were measured in December 2026 on one PC (RTX 3070 Laptop GPU, 1280x1080, DirectX 11).

> [!CAUTION]
> The mod is for the Hideout, the Hero Sandbox and local bot matches only. **Never use it online, VAC can ban your account for it.**

A frame of Deadlock with the mod:

```
 Deadlock reads the mouse                              the mod reads the mouse again
 |                                                                |
 v                                                                v
 |- simulation -|------- recording the 3D scene -------|.. wait ..|warp|- HUD -| Present
 |<------------ movement the picture does not show yet ---------->|
```

The wait only happens when the graphics card is the limit. Otherwise the warp follows the 3D scene at once.

## 1. Between the 3D scene and the HUD

[prehud_handoff.h](../src/prehud_handoff.h) follows the render targets, copies, depth clears and draw calls of each frame. In Deadlock a frame looks
like this:

1. G-buffer: 4 or 5 full-size targets with the scene's depth
2. The depth is copied to a second texture, which the later passes use
3. Lighting, transparent things, enemy outlines, tone mapping
4. The last post-processing pass writes into the final color target, with no depth bound
5. The final color target is bound again, now with the copied depth. First come the silhouettes of enemies behind walls, which still belong to the
   scene. **The next draw call is HUD**, and right before it the mod warps the picture.

Everything in the scene is warped, also outlines, silhouettes and transparent things. Everything that Deadlock draws later is not: health bars,
minimap, crosshair, shop, HUD mods and the Steam overlay. This was checked with test warps of 5° in the sandbox, in the shop and in a match: ammo, health,
souls, abilities, top bar, crosshair, minimap, portrait and shop did not move by a single pixel.

The warp gets a depth buffer that is known to hold the scene of this frame, never one that the HUD has cleared already.

## 2. Mouse movement the picture does not show yet

[raw_input.cpp](../src/raw_input.cpp) looks at the mouse data that Deadlock itself fetches with `GetRawInputBuffer`. It registers no device of its own
and does not disturb the game.

The baseline is the Reflex marker `INPUT_SAMPLE`. **The camera of frame N contains exactly the mouse counts that arrived up to `INPUT_SAMPLE(N)`.**
`SIMULATION_END` comes about 1.6 ms later, and using it would lose half of the movement. The markers of different frames overlap, because Deadlock
simulates the next frame while it renders the current one, so they are matched by their frame number.

## 3. From mouse counts to degrees

- The turn per count is `m_yaw × 2 × sensitivity`. The settings are read from the game's files.
- When the field of view changes, the turn changes with it: `fov / hero fov`, for example 0.556 when aiming at 50° and 1.222 in the speed boost of the
  zipline at 110°. The current field of view comes from the constant buffer of the G-buffer pass, without waiting for the GPU
  ([camera_probe.h](../src/camera_probe.h)).
- The files are not the whole truth. There are sensitivities per hero, and players change settings while they play. So
  [mouse_gain.h](../src/mouse_gain.h) compares the mouse counts with the cameras that are really rendered and corrects the result. It also notices when
  the camera ignores the mouse, for example when you already look straight up.

In 44,080 recorded frames with mouse movement, the computed turn matched Deadlock's camera in 97.7 %, within the camera's own step of 1/32°.

## 4. The camera's circle around the hero

The camera hangs about 100 units behind and 41 units beside the point it turns around, so turning also moves it on a circle. If the warp does not know
that, near things slide along with the view.

[camera_orbit.h](../src/camera_orbit.h) finds the offset by comparing how far the camera has moved with how far it has turned. It is different from hero to
hero and changes when you aim or when a wall pushes the camera closer.

## 5. The warp and the edges

[latewarp_dx11.cpp](../src/latewarp_dx11.cpp) calls NVIDIA's `nvngx_latewarp.dll` (NGX feature 15) with the finished 3D picture, its depth, the camera it was
rendered with and the camera of this moment. Turning sideways goes around the world's vertical axis, so the horizon stays level when you look up or
down.

Circling around the hero uncovers background beside them. NVIDIA's warp fills that place with a second copy of the hero's edge, and the outline around the
hero stays behind, because its pixels have the background's depth. Three small compute shaders repair this, only in the parts of the picture where it can
happen, usually a few percent.

All of it takes the graphics card about 0.12 ms when you turn by up to 1° per frame and 0.28 ms at 3°, and the CPU 0.05 ms. When the mouse does not
move, nothing has to be done.

## 6. Reading the mouse later

If the graphics card is the limit, it is most of a frame behind when Deadlock has recorded the scene. Mouse movement that is read at that moment is just as
old when the picture is done. The render thread has time to spare then, it would only wait in `Present` a little later.

So [late_mouse_read.h](../src/late_mouse_read.h) submits the scene piece by piece while it is being recorded, waits at the handoff until the card is almost
ready for the warp, and only then reads the mouse. "Almost" is 1.2 ms, so that the card does not run out of work and the frame rate stays the same.

| Hero Sandbox, graphics card at its limit | Camera | Clicks | Frame rate |
| --- | --- | --- | --- |
| Without Reflex 2 | 13.1 ms | 13.1 ms | 163 FPS |
| NVIDIA's warp alone | 9.8 ms | 13.8 ms | 155 FPS |
| With the mouse read later | **4.5 ms** | 14.4 ms | 160 FPS |

If the CPU is the limit, there is no time to spare and nothing is changed. [scene_progress.h](../src/scene_progress.h) measures how far the card is behind,
without waiting for it.

"Read the Mouse Later When the GPU Is the Limit" in the F8 settings switches this off.

## 7. Keeping clicks fast

Waiting has a side effect. Deadlock simulates the next frame while the render thread waits, much too early, and by the time the render thread gets to it, its
input is old. At first, clicks were 2.4 ms slower at 175 FPS and 12 ms slower at 55 FPS.

[simulation_gate.h](../src/simulation_gate.h) holds the simulation back inside `NvAPI_D3D_Sleep`, the place where Reflex does the same. The next frame reads
its input so late that it is ready just in time for the render thread. That moment is not predicted but measured: 9 of 10 frames have to be ready in time.
With that, clicks are about 1 ms slower at 160 FPS, and half of it is the time the warp itself takes.

## 8. How the delay is measured

`NvAPI_D3D_GetLatency` gives NVIDIA's time stamps for every frame. From them:

- **Clicks and keys:** from the input sample of a frame to the end of its work on the graphics card
- **Turning the camera with Frame Warp:** from the moment the warp has read the mouse to the same end

Half the time between two frames is added to both, because an input waits that long for the next reading on average. Mouse, USB and monitor are not included.
The variants are measured in turns while the mouse moves all the time, and Deadlock's own Reflex is on in all of them.
[measure_latency.py](../tests/measure_latency.py) does this on any PC.

## What the mod hooks

- DXGI: `Present`, `Present1`, `ResizeBuffers`
- Direct3D 11: `D3D11CreateDevice` and nine functions of the immediate context (render targets, draw calls, copies, depth clears)
- NVAPI: `NvAPI_D3D_SetLatencyMarker`, `NvAPI_D3D_Sleep`
- Windows: `GetRawInputBuffer`

It changes the finished 3D picture, the moment when the simulation starts and, only while its own menu is open, the mouse input.

## Notes for Valve

`rendersystemdx11.dll` and `rendersystemvulkan.dll` already contain Frame Warp (`LateWarpEvaluate`, `Latewarp.HudlessColor` and so on).
[SteamDB's record](https://github.com/SteamTracking/GameTracking-Deadlock/commit/4e1ddc369c6014d66e47ffc453c165aba7cc0a55) has it since 25 February 2025, and it is in
Counter-Strike 2 and Dota 2, too. As far as I can tell nothing uses it yet: `gameinfo.gi` sets `NVNGX/SupportsDLSS` but not `NVNGX/ReflexLateWarp`, the name that
stands next to it in the renderer, and the game comes without `nvngx_latewarp.dll`. If you would like to change that, these are the things that cost the most time
here, and most of them are much easier inside the engine:

1. **Where:** after post-processing and the silhouettes of enemies behind walls, right before the first health bar and Panorama.
2. **Baseline:** the mouse input that the simulation has used for this frame, which is what your `INPUT_SAMPLE` marker says.
3. **The camera moves, too.** It turns around the hero, not around itself. Leave that out, and near things slide along with the view. You know the pivot, the
   mod has to measure it.
4. **Exact values:** the camera in the constant buffer is rounded to 1/32 of a degree and 1/32 of a unit. The unrounded one would be better for the warp.
5. **Outlines** have the depth of the background behind them, so a depth-based warp leaves them behind. Give them the hero's depth, or draw them after the warp.
6. **Bars and names above heroes** should be placed with the warped camera. The mod cannot do that, so they are a fraction of a degree off while you turn.
7. **When the GPU is the limit, read the mouse as late as possible, and hold back the simulation as well.** The first brought the camera from 9.8 to 4.5 ms, and
   without the second, clicks get much slower.
8. **Something else I noticed:** in very long frames (20 ms and more) 25 to 50 % of the mouse movement never reached the camera that Deadlock renders.
