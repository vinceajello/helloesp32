Import("env")
import os

libdeps_dir = env.subst("$PROJECT_LIBDEPS_DIR/$PIOENV")
hdr = os.path.join(libdeps_dir, "PNGdec", "src", "PNGdec.h")
if os.path.isfile(hdr):
    with open(hdr, "r", encoding="utf-8") as f:
        text = f.read()
    old = "#define PNG_MAX_BUFFERED_PIXELS (640*4 + 1)"
    new = "#ifndef PNG_MAX_BUFFERED_PIXELS\n#define PNG_MAX_BUFFERED_PIXELS (640*4 + 1)\n#endif"
    if old in text and "#ifndef PNG_MAX_BUFFERED_PIXELS" not in text:
        with open(hdr, "w", encoding="utf-8") as f:
            f.write(text.replace(old, new, 1))
        print("[patch_pngdec] Enabled PNG_MAX_BUFFERED_PIXELS override in PNGdec.h")

