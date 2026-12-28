"""Keeps the firmware version label (esp_app_desc_t.version) equal to `git describe`.

ESP-IDF takes the app version from `version.txt` in the project root, or from
`git describe`, at CMake configure time only. PlatformIO re-runs CMake only when a
CMakeLists.txt or sdkconfig changes, so without help the label stays at the commit of the
last configure. This pre-script writes `git describe --always --tags --dirty` to
`version.txt` (git-ignored) and, when the value changed, touches the root CMakeLists.txt so
PlatformIO reconfigures. Only tracked changes make the label `-dirty`; untracked and
ignored files (PLAN.md, generated sources) do not.

So a build made from a clean, committed tree is labelled with that commit's hash, and a
build with uncommitted edits says `-dirty`, which is what it is.
"""
import os
import subprocess


def update(project_dir):
    """Write `git describe` to version.txt; on change, touch CMakeLists.txt to force a reconfigure.

    Falls back to 'unknown' when git is missing or the folder is not a repository.
    """
    try:
        ver = subprocess.run(["git", "describe", "--always", "--tags", "--dirty"], cwd=project_dir,
                             capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        ver = "unknown"
    path = os.path.join(project_dir, "version.txt")
    old = None
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            old = f.read().strip()
    if old != ver:
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(ver + "\n")
        os.utime(os.path.join(project_dir, "CMakeLists.txt"))  # force a CMake reconfigure
        print("firmware version: %s (was %s)" % (ver, old))


# Under PlatformIO, Import and env exist (SCons globals); run as a plain script they do not and
# the project root is taken from this file's location.
try:
    Import("env")  # noqa: F821  (PlatformIO pre-script)
    update(env.subst("$PROJECT_DIR"))  # noqa: F821
except NameError:
    update(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
