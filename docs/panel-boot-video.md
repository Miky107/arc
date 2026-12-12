# Panel boot and sleep video

The 6.67" panel (HONGTAI, fw 3.4, `D215-NOR-JD9365-6.67inch-hor`) plays a video
from its own flash whenever no host drives it:

| File on the panel | Plays when | Upload key |
|---|---|---|
| `/data/video/start_video.mp4` | the panel powers up, including with the PC off but still on mains | `0x12` |
| `/data/video/sleep_video.mp4` | the panel is idle (its sleep timeout) | `0x13` |

The factory start video was an animated war tank. On arc both files are now a
black 1080x2400 H.264 clip of 2 s (AMOLED, so black is dark pixels). They live
in the panel's flash: reboots and power cuts keep them, and arc does nothing
at runtime. **A panel firmware update (OTA) or a factory reset may bring the
tank back**; then run the steps below again.

## Restore the black videos

On arc (the player holds the port, so stop it first):

```sh
ffmpeg -f lavfi -i color=black:s=1080x2400:r=30:d=2 -c:v libx264 -pix_fmt yuv420p black.mp4
systemctl --user stop arc-panel arc-strip
python3 -I tools/panel_boot_video.py info  /dev/ttyACM1             # must print "width":2400
python3 -I tools/panel_boot_video.py start /dev/ttyACM1 black.mp4
python3 -I tools/panel_boot_video.py sleep /dev/ttyACM1 black.mp4
systemctl --user start arc-panel arc-strip
```

The port number can change; `info` refuses (and sends nothing else) on any
screen that does not report `"width":2400`, so try each `/dev/ttyACM*`. Any
MP4/H.264 in portrait 1080x2400 works, with the landscape picture turned -90.

## Protocol

Frames are `55 AA len_le16 key payload sum16_le` (len counts the whole frame;
the sum is over every byte before it). `0x06` returns the device info as JSON.
`0x12`/`0x13` with `size_le32` arm the start/sleep file, which the panel opens
truncated in place; `0x0A` chunks `[seq_le16][len_le16][bytes]`, seq from 1,
fill it and the panel closes it when the byte count reaches size. There is no
read-back command, so the factory video cannot be copied off the panel first.

The script sends only `0x06`, `0x12`/`0x13` and `0x0A`. Never send `0x0C`
(OTA): a wrong payload can brick the panel. A failed upload leaves a partial
file; arm again and resend from seq 1.
