DEADLOCK REFLEX 2 (unofficial mod)
==================================

NOT FOR ONLINE MATCHES. This mod loads its own code into Deadlock. If you play
online with it, VAC, Valve's anti-cheat, can ban your Steam account, and VAC bans
are permanent. The mod is made for the Hideout, the Hero Sandbox and local matches
against bots. The launcher switches VAC off (-insecure).


SETUP

1. Put NVIDIA's nvngx_latewarp.dll into the folder "runtime".
   It belongs to NVIDIA and is not part of this download. It comes with THE FINALS,
   a free game on Steam: look in the game's folder, below
   Engine\Plugins\Runtime\Nvidia. Never take it from a "DLL download" site. It has
   to be signed by NVIDIA Corporation (right-click the file, Properties, Digital
   Signatures).
2. Start Steam.
3. Start Launch_Deadlock_Reflex2.cmd.

You need Windows 10 or 11 and a GeForce RTX graphics card with a current driver.
If Windows says that MSVCP140.dll was not found, install Microsoft's Visual C++
Redistributable for X64:
https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist


IN THE GAME

F8 or Insert   opens the settings
F9             switches Reflex 2 off and on, to compare
Hero Sandbox   press ESC in the Hideout, then Play and Sandbox Mode


LEAVING VAC ON

Launch_Deadlock_Reflex2.cmd --no-insecure leaves VAC on. THAT CAN COST YOU YOUR
ACCOUNT: one online match is enough to get banned, VAC bans are permanent, and the
mod does not hide from VAC. The launcher warns you and asks before it does this.


REMOVING THE MOD

Close Deadlock and delete this folder. Nothing is installed, and a normal start
from Steam is a normal Deadlock. Valve writes that VAC looks for cheats INSTALLED
on a computer, so if you want to be on the safe side, delete the folder before you
play online.


The source code, the measurements and the known limits are on the GitHub page of
this mod. There is no warranty of any kind. It is not made, sponsored or endorsed
by Valve or NVIDIA. For licenses see LICENSE, THIRD_PARTY_NOTICES.md and the
folder "licenses".
