# Deadlock Reflex 2 (unofficial)

**This mod runs NVIDIA Reflex 2 Frame Warp in Valve's Deadlock, on DirectX 11.** Every picture you see is normally a few milliseconds behind your
mouse. Frame Warp reads the mouse once more when the 3D picture is finished and turns it to where you are looking by then. With the graphics card at
its limit, that cuts the delay of the camera from 13.1 to 4.5 ms on an RTX 3070 Laptop GPU. The HUD is drawn afterwards and stays exactly in its place.
None of the game's files or settings are changed.

![The Hero Sandbox. The world swings to the left and to the right, the HUD stays in the same place](docs/swing.webp)

*A test: the mod turns the finished picture by up to 4° to each side, far more than in play. The world swings, the HUD does not move by a
single pixel.*

## ⛔ Not for online matches

> [!CAUTION]
> **This mod loads its own code into Deadlock. If you play online with it, VAC, Valve's anti-cheat, can ban your Steam account, and
> [VAC bans are permanent](https://help.steampowered.com/en/faqs/view/571A-97DA-70E9-FF74).**
>
> - **VAC is off unless you ask for it.** The launcher starts Deadlock with `-insecure`, which keeps you away from the servers that VAC protects.
>   That leaves the Hideout, the Hero Sandbox and local matches against bots, and those are what the mod is made for.
> - **`--no-insecure` leaves VAC on, and that can cost you your account.** The launcher warns you and asks before it does this, see
>   [Leaving VAC on](#leaving-vac-on).
> - This is a demonstration, published in the hope that Valve will build Reflex 2 into Deadlock. It is not meant for playing against other people.
> - You use it entirely at your own risk. There is no warranty of any kind.
> - It is not made, sponsored or endorsed by Valve or NVIDIA.

## Valve already has the code

Deadlock's own `rendersystemdx11.dll` and `rendersystemvulkan.dll` contain code for Frame Warp.
[SteamDB's record of the game's files](https://github.com/SteamTracking/GameTracking-Deadlock/commit/4e1ddc369c6014d66e47ffc453c165aba7cc0a55) has it since
25 February 2025, and the same code is in
[Counter-Strike 2](https://github.com/SteamTracking/GameTracking-CS2/blob/HEAD/game/bin/win64/rendersystemdx11_strings.txt) and
[Dota 2](https://github.com/SteamTracking/GameTracking-Dota2/blob/HEAD/game/bin/win64/rendersystemdx11_strings.txt) today. As far as I can tell, nothing
uses it: Deadlock comes without NVIDIA's `nvngx_latewarp.dll`, and its configuration does not switch Frame Warp on. That does not mean that Valve plans to.

The mod leaves that code alone and does the work itself. What I learned on the way is written down as
[notes for anyone at Valve](docs/HOW_IT_WORKS.md#notes-for-valve) who would like to build it into the game properly.

## How much faster is it?

Average time from an input to the finished picture, at 1280x1080 on an RTX 3070 Laptop GPU. **Deadlock's normal NVIDIA Reflex is on in every
column**, so this is what Reflex 2 adds to it.

| | Turning the camera: without → with | | Clicks and keys: without → with | Frame rate: without → with |
| --- | --- | --- | --- | --- |
| Hero Sandbox | 5.9 → **3.1 ms** | −47 % | 5.9 → 6.0 ms | 360 → 360 FPS |
| Local match on the full map | 7.6 → **4.0 ms** | −47 % | 7.6 → 8.0 ms | 304 → 298 FPS |
| The same with 12 more heroes | 10.0 → **5.2 ms** | −48 % | 10.0 → 10.4 ms | 231 → 221 FPS |
| Hero Sandbox, graphics card at its limit | 13.1 → **4.5 ms** | −66 % | 13.1 → 14.4 ms | 163 → 160 FPS |
| Hero Sandbox, slowed down to 60 FPS, 1920x1080 | 36.3 → **10.5 ms** | −71 % | 36.3 → 35.4 ms | 60 → 59 FPS |

What these numbers mean, and what they do not:

- **Only turning the camera gets faster.** Clicks and movement keys still go through the whole game. At normal frame rates they even
  take a little longer: up to 0.4 ms, and about 1 ms when the graphics card is at its limit.
- **Mouse, USB and monitor are not included.** They take the same time with and without the mod. What you can feel is the difference in
  milliseconds, not the percentage.
- The times come from NVIDIA's own time stamps of every frame (`NvAPI_D3D_GetLatency`) and from the moment the warp reads the mouse. An input
  waits half a frame for the next reading on average, and that is included.
- In the last two rows the graphics card got extra work to do. At 163 FPS, NVIDIA's warp alone brings the camera from 13.1 to 9.8 ms. The rest
  comes from [reading the mouse later](docs/HOW_IT_WORKS.md#6-reading-the-mouse-later).
- **A camera sees the same.** In a 240 FPS phone video of the last row, the picture follows a turn of the mouse after about 47 ms without the mod
  and about 20 ms with it (average of 12 and 30 turns). Mouse and monitor are included there. The difference is 27 ms, in the table it is 26 ms.
- This is one PC. `tests\measure_latency.py` repeats the measurement on yours.

## What you need

- Windows 10 or 11 and Deadlock on Steam
- a GeForce RTX graphics card with a current driver
- `nvngx_latewarp.dll` from NVIDIA, see step 2
- Microsoft's [Visual C++ Redistributable](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist) for X64. Many gaming PCs have it already. If yours
  does not, Windows says that `MSVCP140.dll` was not found.

## Setup

1. Download the zip of the [latest release](../../releases/latest) and unpack it. Or [build the mod yourself](#building-it-yourself).
2. Put **`nvngx_latewarp.dll`** into the folder `runtime`. This file is Frame Warp itself. It belongs to NVIDIA and is **neither included here nor
   downloaded**.
   - It comes with THE FINALS, a free game on Steam. Look for it in the game's folder, below `Engine\Plugins\Runtime\Nvidia`. Another project about
     Frame Warp [shows how to get only NVIDIA's files](https://github.com/chasmlol/reflex2-warp-lab#1-get-the-reflex-2-files-from-the-finals) from your own
     Steam account, without the rest of the game.
   - NVIDIA has [announced a public Reflex 2 SDK](https://www.nvidia.com/en-au/geforce/news/reflex-2-frame-warp-available-now-in-the-finals/), which will
     be the better source. NVIDIA's license decides what you may do with the file, not this project.
   - The mod was made with version 310.7.0. `certutil -hashfile runtime\nvngx_latewarp.dll SHA256` shows
     `4cd075c1602458f731480db39c8c84965fb15c36e77c5ecc3304a6c199a893d2` for it.
   - Never take it from a "DLL download" site. Right-click the file, choose Properties, then Digital Signatures: it has to be signed by NVIDIA
     Corporation.
3. Start Steam, then start Deadlock with **`Launch_Deadlock_Reflex2.cmd`**.

The files in the zip are not signed, so Windows may warn about an unknown publisher, and Smart App Control blocks them if it is switched on. An antivirus
program can complain as well: the launcher loads a DLL into another program, and cheats do that, too. If you would rather not trust a stranger's program,
read the code and build it yourself.

To remove the mod, delete its folder. It installs nothing, and a normal start from Steam is a normal Deadlock. Valve writes that VAC looks for cheats
*installed* on a computer, so if you want to be on the safe side, delete the folder before you play online.

### Building it yourself

You also need [Git for Windows](https://git-scm.com/download/win), which includes Git LFS, and Visual Studio or the free
[Build Tools for Visual Studio](https://visualstudio.microsoft.com/downloads/) with the workload "Desktop development with C++".

1. Download the project and run **`get_deps.cmd`** in its folder. It gets Dear ImGui, MinHook and NVIDIA's NGX SDK from their own GitHub
   repositories.
2. Put `nvngx_latewarp.dll` into the folder `runtime`, as described above.
3. Run **`build.cmd`**. It takes less than a minute.

## Using it

- **F8** or **Insert** opens the settings, **F9** switches Reflex 2 on and off, so that you can compare.
- To get into the Hero Sandbox, press ESC in the Hideout, then **Play** and **Sandbox Mode**.
- **Test Yaw** and **Test Pitch** in the settings turn the world by a fixed angle. That shows what is warped and that the HUD is not.

![The settings of the mod](docs/settings.png)

The launcher takes your launch options from Steam (it only reads them), adds `-dx11` and `-insecure` and leaves out `-vulkan`. Further options go
after two dashes: `Launch_Deadlock_Reflex2.cmd -- +fps_max 300`. With `--status` it shows what it has found and does not start the game.

### Leaving VAC on

`Launch_Deadlock_Reflex2.cmd --no-insecure`, typed into a terminal in the mod's folder, starts Deadlock without `-insecure`. VAC is on then, and online
matches are possible. **I advise against it:**

- One online match is enough to get banned. VAC bans are permanent, Steam Support does not remove them, and other accounts with the same phone number
  [can be banned as well](https://help.steampowered.com/en/faqs/view/647C-5CC1-7EA9-3C29).
- The mod does not hide from VAC. Nobody can promise you that it is safe.

The launcher shows this as a big warning first and starts the game only after you have typed the words it asks for. It asks every time, and without the
switch VAC is off again.

## Known limits

- **It only knows about turning.** When you walk or when something else moves, the picture is as old as before.
- **The edge of the screen:** a turn uncovers a strip that was never rendered, about 13 pixels wide at 0.5°, 25 at 1° and 48 at 2° per frame (at
  1280x1080). NVIDIA's warp fills it with the unwarped picture. You can hardly see it at 1°, at 2° there is a faint seam.
- **Around your hero** there are fine specks when you turn by 3° or more within one frame.

  ![Two pictures of the Hero Sandbox. In the second one the world is turned to the left, the HUD is in the same place](docs/hud_stays.jpg)

  *Left: a normal frame. Right: the same scene turned by a test warp of 5°, far more than in play. The strip on the right and the specks around
  the hero are places that the rendered picture does not show, so Frame Warp has to fill them in.*

- **Bars and names above heroes** belong to the HUD, so they stay where they were rendered while the hero below them is warped.
- **Native resolution only.** With DLSS, FSR or a render scale below 100 % the mod does nothing. There is no support for Vulkan.
- **Tested on one PC:** Windows 11, RTX 3070 Laptop GPU, driver 621.47, 1280x1080 and 1920x1080 in exclusive fullscreen without V-Sync, Deadlock
  of December 2026, with the HUD mod CompLock HUD++. A Deadlock update can change how the game draws its frames. Then the mod does not find the
  right place and leaves the picture alone.
- **`--attach`** loads the mod into a Deadlock that is already running with `-insecure`. Frame Warp often cannot start then, because Deadlock has
  already set up NVIDIA's runtime without it. The settings show the reason.
- Deadlock crashes when it is started with `+map hero_testing`, also without this mod. Use the menu instead.

## How it works

1. **The right place:** the mod follows Deadlock's drawing calls and steps in exactly between the finished 3D picture and the first piece of HUD.
2. **The right movement:** it counts the mouse movement since the moment when Deadlock read the mouse for the frame that is being drawn.
3. **The right turn:** sensitivity and field of view come from the game's files and are checked against the cameras that Deadlock really renders.
   The camera's circle around the hero is measured, too.
4. **The warp:** NVIDIA's `nvngx_latewarp.dll` turns the picture. After that, three small shaders repair the edges around the hero. This takes the
   graphics card 0.1 to 0.3 ms.
5. **The right time:** when the graphics card is the limit, the mouse is read only when the card is almost ready for the warp, and the game starts on
   its next frame just in time.

[docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md) has the details, and **notes for anyone at Valve** who would like to build this into the game properly.

The mod sends nothing over the network and writes only into its own folder. (NVIDIA's runtime also keeps files in `C:\ProgramData\NVIDIA\NGX`.) It works
with the picture, the depth, the camera and the mouse, and it does not look at anything else in the running game.

## Development

- `tests\run_unit_tests.cmd` builds and runs all tests. With `cpu` it runs the 219 checks that need no graphics card, with `gpu` the 75 that need an RTX
  card and `runtime\nvngx_latewarp.dll`. NVIDIA's runtime prints errors about other features that it does not find. They do not matter, the last lines
  count. The tests also run the launcher, but with a made-up Steam and Deadlock, never with yours.
- For live tests, set the environment variable `REFLEX2_VERIFY_DIR` to an empty folder before you start the launcher. The mod then takes commands from
  there and saves pictures and recordings, see [src/verify_harness.h](src/verify_harness.h). Without the variable this code does nothing.
- `python tests\record_demo.py` starts Deadlock ready for recording a demo. It swings the world while the HUD stays in its place, or slows the graphics card
  down so that the difference between F9 off and on is easy to film.
- `package.cmd 1.0.0` builds the zip for a release. NVIDIA's `nvngx_latewarp.dll` never gets into it.

## License

The code in this repository is under the [MIT License](LICENSE). Libraries, NVIDIA's files and trademarks are covered in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
