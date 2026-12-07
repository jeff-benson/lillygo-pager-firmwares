# PlatformIO pre-build step: regenerate main/drive.img (the sniffer mode's read-only
# USB drive with the bridge apps) from tools/ and mac-app/build. See tools/make-drive.py.
import subprocess
import sys

Import("env")  # noqa: F821  (provided by PlatformIO)

subprocess.check_call([sys.executable, env.subst("$PROJECT_DIR/tools/make-drive.py")])  # noqa: F821
