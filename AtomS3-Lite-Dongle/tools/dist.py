# PlatformIO post-build step: copy the app image to dist/AtomS3-Lite-Dongle.bin.
# That file is what goes on the SD card for an SD-card firmware loader (e.g. Launcher).
import os
import shutil

Import("env")  # noqa: F821  (provided by PlatformIO)


def copy_dist(source, target, env):
    dist = os.path.join(env.subst("$PROJECT_DIR"), "dist")
    os.makedirs(dist, exist_ok=True)
    out = os.path.join(dist, "AtomS3-Lite-Dongle.bin")
    shutil.copyfile(str(target[0]), out)
    print("dist: " + os.path.relpath(out, env.subst("$PROJECT_DIR")))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", copy_dist)  # noqa: F821
