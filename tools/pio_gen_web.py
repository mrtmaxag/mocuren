# PlatformIO pre-build hook: refresh src/web_ui_html.c from src/web/index.html
# so `pio run` can never ship a stale embedded page. The generator is
# idempotent, so an unchanged page does not touch the file (and does not
# invalidate the build).
import os
import subprocess
import sys

Import("env")  # noqa: F821 - provided by SCons

_ROOT = env.subst("$PROJECT_DIR")  # noqa: F821
_GEN = os.path.join(_ROOT, "tools", "gen_web_ui.py")

subprocess.check_call([sys.executable, _GEN])
