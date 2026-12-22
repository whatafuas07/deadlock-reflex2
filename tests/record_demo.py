r"""Starts Deadlock ready for recording the two clips that show what the mod does.

    python tests\record_demo.py

Steam has to be running and Deadlock closed. The script starts the game with the launcher (VAC off) and then waits for one of these:

    1  the world swings to the left and right while the HUD stays in its place, for a screen recording
    2  the graphics card gets so much extra work that the game runs at about 60 FPS, for filming the screen with F9 off and on
    3  measures the delay without and with Reflex 2 as it is now, for the caption. Keep moving the mouse
    4  takes the extra work away again

After each choice there are 8 seconds to switch back to the game and to start the recording. Say in the caption of the first clip that the swing is a test and far
more than in play, and in the caption of the second one that the graphics card was slowed down on purpose.
"""
import math, os, subprocess, sys, tempfile, time
from measure_latency import command, measure

SWING_DEG, SWINGS, SWING_SEC, REST_SEC = 4.0, 3, 2.4, 1.0
TARGET_FPS, COUNTDOWN_SEC = 60, 8
LAUNCHER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bin", "Reflex2Launcher.exe")


def frame_ms(folder, frames=100):
    """Average time per frame. The first frames are left out, a new load needs a moment"""
    command(folder, "wait 20")
    start = time.time()
    command(folder, "wait %d" % frames)
    return 1000.0 * (time.time() - start) / frames


def swing_angles(ms):
    """One angle per frame: at rest, a few swings that begin and end softly, at rest again, so that the clip can loop"""
    rest, moving = round(1000 * REST_SEC / ms), round(1000 * SWINGS * SWING_SEC / ms)
    angles = [SWING_DEG * math.sin(math.pi * i / moving) ** 0.5 * math.sin(2 * math.pi * SWINGS * i / moving) for i in range(moving)]
    return [0.0] * rest + angles + [0.0] * rest


def swing(folder):
    angles = swing_angles(frame_ms(folder))
    command(folder, "menu 0;enabled 1;" + ";".join("yaw %.3f;wait 1" % a for a in angles) + ";yaw 0")


def slow_down(folder):
    """Finds the amount of extra work for the target frame rate: once the card is the limit, the time per frame grows evenly with it"""
    target, work = 1000.0 / TARGET_FPS, 2500
    for _ in range(5):
        command(folder, "gpuload %d" % work)
        ms = frame_ms(folder)
        if abs(ms - target) < 0.04 * target:
            break
        command(folder, "gpuload %d" % (2 * work))
        per_round = (frame_ms(folder) - ms) / work
        work = min(4 * work, max(100, round(work + (target - ms) / max(per_round, 1e-5))))
    command(folder, "gpuload %d" % work)
    print("The game runs at %.0f FPS now. F9 switches Reflex 2 off and on." % (1000.0 / frame_ms(folder)))


def main():
    folder = tempfile.mkdtemp(prefix="deadlock_reflex2_demo_")
    if subprocess.run([LAUNCHER], env=dict(os.environ, REFLEX2_VERIFY_DIR=folder)).returncode:
        sys.exit("Deadlock was not started, see above.")
    print("\nIn the game: press ESC in the Hideout, then Play and Sandbox Mode. Close all menus, then come back here.")
    actions = {"1": swing, "2": slow_down, "3": lambda f: measure(f, rounds=2), "4": lambda f: command(f, "gpuload 0")}
    while True:
        choice = input("\n1 swing   2 slow down to %d FPS   3 measure   4 full speed   Enter ends this script: " % TARGET_FPS).strip()
        if not choice:
            break
        if choice in actions:
            if choice != "3":  # the measurement has its own countdown
                print("Switch to the game ...")
                time.sleep(COUNTDOWN_SEC)
            actions[choice](folder)
            print("Done.")


if __name__ == "__main__":
    main()
