r"""Measures the input delay without and with Reflex 2 Frame Warp, in turns, on your own PC.

    set REFLEX2_VERIFY_DIR=C:\some\empty\folder
    Launch_Deadlock_Reflex2.cmd
    (in the game: go to the Hero Sandbox and close all menus)
    python tests\measure_latency.py C:\some\empty\folder

Switch back to the game within 5 seconds and keep moving the mouse until the FPS stop changing, about half a minute.

The delay is the average time from a mouse movement or a click to the moment the graphics card has finished the picture that shows
it. It is computed from NVIDIA's own timestamps of every frame (NvAPI_D3D_GetLatency) and the moment the warp has read the mouse. An
input happens at a random time and so waits half a frame for the next reading on average, which is included. The mouse itself and the
monitor add their own delay, which the mod does not change. Frame Warp only makes camera movement faster, clicks and keys still go
through the whole game. Deadlock's normal NVIDIA Reflex is active in both cases if it is switched on in the game's settings.
"""
import csv, os, sys, time
from bisect import bisect_left

ROUNDS, FRAMES = 4, 300
VARIANTS = (("without", "enabled 0;lateread 0"), ("with", "enabled 1;lateread 1"))
INPUT_SAMPLE, HANDOFF = "6", "103"


def command(folder, text, timeout=60):
    """Runs harness commands inside the game (see src/verify_harness.h) and waits until they are done"""
    done, tmp = os.path.join(folder, "done.txt"), os.path.join(folder, "cmd.tmp")
    if os.path.exists(done):
        os.remove(done)
    with open(tmp, "w") as f:
        f.write(text.replace(";", "\n") + "\n")
    os.replace(tmp, os.path.join(folder, "cmd.txt"))
    end = time.time() + timeout
    while not os.path.exists(done):
        if time.time() > end:
            sys.exit("Deadlock does not answer. Was it started by the mod with REFLEX2_VERIFY_DIR set to " + folder + "?")
        time.sleep(0.02)


def read(folder, name):
    with open(os.path.join(folder, name + ".csv"), newline="") as f:
        return list(csv.DictReader(f))


def delays(folder, warped):
    """Delay of camera movement and of clicks in every recorded frame, and the average time between frames, all in ms"""
    frames = {int(r["frame"]): r for r in read(folder, "latency")}
    events = read(folder, "timeline")
    samples = sorted((float(e["ms"]), int(e["id"])) for e in events if e["kind"] == "0" and e["sub"] == INPUT_SAMPLE)
    saved = {}  # frame -> how much newer the mouse data of the warp was than that of the camera
    for e in events:
        if e["kind"] != HANDOFF:
            continue
        age, sampled = float(e["c"]), float(e["ms"]) - float(e["c"])
        near = samples[max(0, bisect_left(samples, (sampled, 0)) - 1):][:2]
        if near and min(abs(ms - sampled) for ms, _ in near) < 0.05:
            saved[min(near, key=lambda s: abs(s[0] - sampled))[1]] = age
    ids = sorted(frames)
    at = lambda i, what: int(frames[i][what]) / 1000.0
    gaps = [at(b, "inputSample") - at(a, "inputSample") for a, b in zip(ids, ids[1:]) if b == a + 1]
    between = sum(gaps) / len(gaps)
    clicks = {i: at(i, "gpuEnd") - at(i, "inputSample") + between / 2 for i in ids if i in saved}
    camera = [clicks[i] - (saved[i] if warped else 0.0) for i in clicks]
    return camera, list(clicks.values()), between


def measure(folder, rounds=ROUNDS):
    """Measures both variants in turns, prints the averages and leaves Reflex 2 switched on"""
    print("Switch to the game and move the mouse ...")
    time.sleep(5)
    results = {name: ([], [], []) for name, _ in VARIANTS}
    for n in range(rounds):
        for name, settings in VARIANTS[::-1] if n % 2 else VARIANTS:
            command(folder, "%s;wait 200" % settings)
            command(folder, "latency %d latency;timeline %d timeline;wait 60" % (FRAMES, FRAMES))
            camera, clicks, between = delays(folder, name == "with")
            results[name][0].extend(camera)
            results[name][1].extend(clicks)
            results[name][2].append(between)
    command(folder, VARIANTS[1][1])
    mean = lambda values: sum(values) / len(values)
    print("Reflex 2   camera movement   clicks and keys   frame rate   (average of %d frames each)" % len(results["with"][0]))
    for name, (camera, clicks, between) in results.items():
        print("%-8s   %12.2f ms   %12.2f ms   %6.0f FPS" % (name, mean(camera), mean(clicks), 1000.0 / mean(between)))
    before, after = mean(results["without"][0]), mean(results["with"][0])
    print("Camera movement arrives %.2f ms earlier (%.0f %%)" % (before - after, 100.0 * (1.0 - after / before)))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    measure(os.path.abspath(sys.argv[1]))
