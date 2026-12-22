# Third-party software

The MIT License in [LICENSE](LICENSE) covers the code of this project and nothing else. None of the software below is part of the
repository. `get_deps.cmd` downloads the libraries from their own sources, and each keeps its own license.

| Software | Used for | License | Source |
| --- | --- | --- | --- |
| [Dear ImGui](https://github.com/ocornut/imgui) 1.91.5 | the settings menu | MIT, Copyright (c) 2014-2024 Omar Cornut | `get_deps.cmd` |
| [MinHook](https://github.com/TsudaKageyu/minhook) | hooking functions | BSD 2-Clause, Copyright (C) 2009-2017 Tsuda Kageyu; contains Hacker Disassembler Engine, Copyright (c) 2008-2009 Vyacheslav Patkov | `get_deps.cmd` |
| NVIDIA NGX SDK (headers and import library) | starting NVIDIA's Frame Warp | [NVIDIA RTX SDKs License](https://github.com/NVIDIA-RTX/Streamline/tree/main/external/ngx-sdk) | `get_deps.cmd`, from NVIDIA's Streamline repository |
| `nvngx_latewarp.dll` 310.7.0 | NVIDIA Reflex 2 Frame Warp itself | proprietary, NVIDIA Corporation | not included and not downloaded, you have to get it yourself |

## The ready-made download

`DeadlockReflex2.dll` in the download contains compiled code of the NVIDIA NGX SDK, Copyright (c) NVIDIA Corporation, of Dear ImGui and of MinHook. The full
license texts are in the folder `licenses` of the download.

- The MIT License does not cover the part that comes from NVIDIA. It stays under the NVIDIA RTX SDKs License: use it only as a part of this mod, do not take it
  out, do not pass it on by itself, and do not put it under an open source license.
- `nvngx_latewarp.dll` is not in the download. It must not be added to it either.

If you build the mod yourself and pass it on, the same conditions apply to you. `package.cmd` makes a download that has the license texts and leaves NVIDIA's
runtime out.

The numbers and layouts of the NVAPI functions the mod watches are those of NVIDIA's public
[nvapi](https://github.com/NVIDIA/nvapi) headers (MIT License).

# Trademarks

This is an unofficial hobby project. It is not made, sponsored, endorsed or supported by Valve Corporation or NVIDIA Corporation.
NVIDIA, GeForce RTX and Reflex are trademarks of NVIDIA Corporation. Valve, Steam and Deadlock are trademarks of Valve Corporation.
They are used here only to say what the software works with.
