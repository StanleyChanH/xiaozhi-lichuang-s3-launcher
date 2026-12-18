# Launcher images

`background.png` is the background of every launcher screen: a deep navy gradient with a
cyan and a violet glow, a faint grid and a few HUD marks. `launcher_background.c` is the
same picture as a 320x240 RGB565 array for LVGL (`launcher_background`), so no decoder or
extra memory is needed to draw it. The script draws the picture in code; there is no
source photo.

Regenerate both after changing the picture:

    python scripts/launcher/gen_background.py

Requires Pillow. `SIZE` in the script is the size of the board's screen.
