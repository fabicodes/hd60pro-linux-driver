# Custom NO SIGNAL pictures

While a capture has no usable source (nothing plugged in, the source switched
off, or the few seconds of a mode change) the driver delivers a NO SIGNAL
picture at 2 fps, so applications see a picture instead of a frozen frame or a
timeout. You can replace that picture with one of your own: a logo, "Camera 2
offline", a test card. You don't need to rebuild the driver. You put files in
`/lib/firmware/mz0380/` and load the module again.

## What the driver shows by default

| Capture | Built-in picture |
|---|---|
| H.264, 1920x1080, 1280x720, 720x480 or 720x576 | the card's own NO SIGNAL logo, centred on black |
| raw (`YU12`, `NV12`, `YV12`), any size | black with "NO SIGNAL" written across it |

A custom picture replaces the built-in one for one size and one kind of
capture (H.264 or raw). Sizes and kinds you don't provide keep the built-in
picture. The same pictures are used on every port of every card the module
drives.

## The files

For each capture size you want to change, up to two files:

| File | Used for | Contents |
|---|---|---|
| `/lib/firmware/mz0380/no-signal-WxH.h264` | H.264 captures | one H.264 access unit in Annex-B form (start codes), containing an SPS, a PPS and an IDR slice, encoding one WxH picture; at most 618,240 bytes |
| `/lib/firmware/mz0380/no-signal-WxH.yuv` | raw captures | one I420 (planar YUV 4:2:0) frame, exactly W x H x 3/2 bytes; limited range, BT.709 for 1280x720 and up, BT.601 below |

`WxH` is one of `1920x1080`, `1280x720`, `720x480`, `720x576`, the capture
sizes the driver supports. An interlaced source (1080i, 480i, 576i) uses the
file of its frame size.

You only provide the raw picture once, as I420. The driver converts it to
`NV12` or `YV12` itself when the application captures in one of those.

## Making the files

The easiest way is the generator script in this repository. It takes any
picture ffmpeg can read (PNG, JPEG, ...), scales it to fit each size with its
aspect ratio kept and black borders, and writes both files for all four sizes:

```bash
scripts/mz0380-no-signal-generate.py --image offline.png --custom-dir out/
```

It needs Python 3, `ffmpeg` with `libx264`, and `ffprobe`. It decodes every
H.264 file again to check its size. To make only some sizes:

```bash
scripts/mz0380-no-signal-generate.py --image offline.png --custom-dir out/ --sizes 1920x1080,1280x720
```

Use a picture in the shape of the capture (16:9 for 1920x1080 and 1280x720).
For 720x480 and 720x576 the picture is squeezed into the 4:3 frame without
correcting for their non-square pixels, so a logo can look slightly narrower
there.

### By hand, without the script

The script runs ffmpeg as below. This is for 1280x720; use the other sizes the
same way, and `out_color_matrix=bt601` for 720x480 and 720x576:

```bash
# the raw picture: one I420 frame
ffmpeg -i offline.png -frames:v 1 \
  -vf "scale=1280:720:force_original_aspect_ratio=decrease:out_color_matrix=bt709:out_range=tv,pad=1280:720:(ow-iw)/2:(oh-ih)/2:black,format=yuv420p" \
  -f rawvideo -pix_fmt yuv420p no-signal-1280x720.yuv

# the H.264 picture: that frame as one self-contained access unit
ffmpeg -f rawvideo -pixel_format yuv420p -video_size 1280x720 -framerate 2 \
  -i no-signal-1280x720.yuv -frames:v 1 \
  -c:v libx264 -preset slow -profile:v high -tune stillimage -qp 12 \
  -x264-params keyint=1:min-keyint=1:scenecut=0:bframes=0:aud=1:repeat-headers=1 \
  -f h264 no-signal-1280x720.h264

# check: must print 1280,720
ffprobe -v error -show_entries stream=width,height -of csv=p=0 no-signal-1280x720.h264
```

Any other encoder works too, as long as the result is a single access unit
with its own SPS and PPS and an IDR slice, at exactly the capture size. Keep
it small: the picture is sent twice a second, and a lower `-qp` only makes the
file bigger.

## Installing

```bash
sudo install -Dm644 -t /lib/firmware/mz0380 out/no-signal-*
sudo modprobe -r mz0380 && sudo modprobe mz0380
```

The driver reads the files once, when the module loads, so load it again after
adding, changing or removing a file. Close the applications that use the card
first, or `modprobe -r` fails because the module is in use.

### If the module loads from the initramfs

Usually the module loads after the root filesystem is mounted, and then the
files above are all it takes. If your system loads it from the initramfs
instead (on Debian/Ubuntu, `lsinitramfs /boot/initrd.img-$(uname -r) | grep
mz0380` lists it), the driver looks for the pictures inside the initramfs,
finds none, and shows the built-in ones until the module is loaded again.
The initramfs tools don't copy these files by themselves, so add them:

- **Debian/Ubuntu** (initramfs-tools): save this as
  `/etc/initramfs-tools/hooks/mz0380-no-signal`, make it executable
  (`sudo chmod +x`), then run `sudo update-initramfs -u`:

  ```sh
  #!/bin/sh
  case "$1" in prereqs) exit 0;; esac
  . /usr/share/initramfs-tools/hook-functions
  for f in /lib/firmware/mz0380/no-signal-*; do
          [ -e "$f" ] && copy_file firmware "$f"
  done
  exit 0
  ```

- **Fedora and others with dracut**: list the files in
  `/etc/dracut.conf.d/mz0380-no-signal.conf`, then run `sudo dracut -f`:

  ```sh
  install_items+=" /lib/firmware/mz0380/no-signal-1920x1080.h264 /lib/firmware/mz0380/no-signal-1920x1080.yuv "
  ```

- **Arch** (mkinitcpio): add the files to `FILES=(...)` in
  `/etc/mkinitcpio.conf`, then run `sudo mkinitcpio -P`.

Do the same again whenever you change the pictures.

### NixOS

Put the files under `lib/firmware/mz0380/` in a derivation and add that
derivation to `hardware.firmware`.

## Checking

The kernel log lists every custom picture that loaded:

```
$ sudo dmesg | grep "NO SIGNAL picture"
mz0380 0000:03:00.0: custom NO SIGNAL picture mz0380/no-signal-1920x1080.h264 (6078 bytes)
mz0380 0000:03:00.0: custom NO SIGNAL picture mz0380/no-signal-1280x720.yuv (1382400 bytes)
```

A file the driver rejects is reported, and the built-in picture stays:

```
mz0380 0000:03:00.0: mz0380/no-signal-1280x720.yuv ignored (1382399 bytes): not one I420 frame of that size; the built-in picture stays
```

`/proc/mz0380-state` shows, per port, which picture the current capture would
get:

```
  placeholder: not shown (source is live) (picture: custom), ...
```

It reads `built-in`, `custom`, or `none at this size`. The last means an
H.264 capture at a size without any picture, which can't happen with the four
sizes above.

To see the picture, start a capture with no source connected, for example
`ffplay -f v4l2 -input_format h264 /dev/video0`.

## Removing

Delete the files and load the module again:

```bash
sudo rm /lib/firmware/mz0380/no-signal-*
sudo modprobe -r mz0380 && sudo modprobe mz0380
```

## Limits

- One picture per size and kind, shared by every port. Different pictures for
  different ports are not supported.
- No animation: the same picture repeats at 2 fps.
- The picture has no sound. Audio during NO SIGNAL is silence, as before.
- The H.264 access unit replaces the card's stream while there is no source,
  so it should match what applications expect from the card: progressive,
  4:2:0, 8 bit. The generator's settings do that. Something exotic (4:4:4, 10
  bit, a different profile) may make a decoder reinitialise or fail.
