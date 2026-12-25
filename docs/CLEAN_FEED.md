# Clean Feed: the Analog picture on your PC

**Clean Feed** sends the picture the goggles receive in Analog to this PC over the USB cable, while you
keep flying in the goggles. It carries the camera's picture only: no menu, no status line and no
recording mark. Use it to show or record a flight in OBS, or to give a spotter a screen.

It is not a capture card and adds no driver: the goggles encode the picture as H.264 and the app brings
it to `tcp://127.0.0.1:5573` on this PC. The app can also save it to an MP4 by itself: see
[Record on this PC](#record-on-this-pc).

<img src="images/app-clean-feed.png" alt="The Clean Feed page while the feed is on and being recorded, with sample values" width="70%">

## Start and stop

1. Start **Analog** and wait for the picture in the goggles.
2. Open the **Clean Feed** page and click **Start Clean Feed**. The page shows the pictures per second
   that arrive and how many players are connected.
3. Click **Stop Clean Feed** when you are done. **Stop Analog** in the app, starting a stream to the goggles
   and closing the app also end it.

Anything else only interrupts it: a camera that changes between NTSC and PAL, Analog closed on the goggles, the
cable pulled, the PC asleep. The page then says what it waits for, and the feed goes on by itself once Analog runs
and there is a camera picture. OBS and other players stay connected and need no click.

<img src="images/app-clean-feed-off.png" alt="The Clean Feed page before the feed is started" width="70%">

## What you get

| | |
|---|---|
| Picture | 640x480 (NTSC) or 640x576 (PAL), as received. A 16:9 camera's picture arrives squeezed into the same 640 columns: show it 16:9. |
| Rate | The camera's own: 59.94 or 50 pictures a second |
| Codec | H.264 High, about 8 Mbit/s, a key picture every 30 pictures |
| Delay | From an LED in front of the camera to the decoded picture on the PC: 74 ms on average, 59 to 89 (30 flashes, NTSC, Standard, N3, 2026-12-25). The player and the monitor come on top. |

The goggles do not scale the picture. Scaling to 1080p there cost so much processor time next to the
live picture that only 24 of 60 pictures a second got through; a PC does it for free.

## Record on this PC

While Clean Feed is on, click **Record** on the page. **Stop recording** ends it. The page shows the
length and size, and **Open folder** opens `Videos\OpenN3Display`, where the clips copied from the
goggles are too. Files are named `CleanFeed-<date>-<time>.mp4`.

- **It is the picture as the goggles encoded it.** The PC saves it and does not encode again, about 60 MB
  a minute. OBS, the preview and other players can run at the same time.
- **It keeps real time.** Pictures that never reached the PC leave the one before them on screen a little
  longer, so the file does not play too fast. Its rate is 59.94 (NTSC) or 50 (PAL), and variable where
  pictures are missing.
- **It says how to show the picture:** 4:3, or 16:9 with a 16:9 camera. The picture itself stays 640 wide.
  An editor that ignores this needs it set in the clip's properties.
- **An interruption completes the file,** and the recording goes on in a new one when the picture is back: a
  change between NTSC and PAL, Analog closed, the cable pulled.
- **It starts at the next key picture,** at most half a second after the click.
- **Stopping Clean Feed or closing the app** completes the file. So does a disk with less
  than 200 MB left: the recording ends and the page says why.
- **If the app or the PC crashes,** the file plays up to about the last second. It then has no ordinary index,
  and some editors refuse it (Windows' own video editor does). This repairs it without encoding again:
  `ffmpeg -i broken.mp4 -c copy repaired.mp4`

## OBS

1. **Sources → + → Media Source.** Clear **Local File**.
2. **Input:** `tcp://127.0.0.1:5573`
3. **Input Format:** `h264`
4. **FFmpeg Options:** `fflags=nobuffer flags=low_delay probesize=32 analyzeduration=0 framerate=60000/1001`
   (the same for NTSC and PAL)
5. **Reconnect Delay:** 1 s. Clear **Restart playback when source becomes active**.
6. Right-click the source → **Transform → Edit Transform** and set the size to 1440x1080 (4:3) or
   1920x1080 (16:9 camera).

OBS connects by itself when you start Clean Feed, and again after you stopped and started it: 1.4 to 4.4 seconds
with a Reconnect Delay of 1 s, about 10 to 13 with OBS's default of 10 s. During an interruption it stays connected
and shows the new picture 0.4 s after the feed is back, also in the other size. It can then be 0.1 to 0.2 s later
than before; this did not add up over eight interruptions (OBS 30.2.2, 16 threads, generated stream).

A Media Source holds about one picture for each processor thread of the PC, with or without hardware
decoding. Measured with OBS 30.2.2 from the app to OBS's output: 0.10 s with 4 threads, 0.18 s with 8,
0.29 s with 16 (PAL, 16 threads: 0.35 s). No setting of the source was found that changes this. After a
hiccup of the PC or the cable it can stay later than before, up to about 1 s in total: OBS plays at the
camera's own pace and does not catch up. **Restart** in the source's media controls usually brings it back.

For the shortest delay click
**Open a preview** on the page (it needs `ffplay`, which comes with FFmpeg) and add that window to OBS
with **Window Capture**. The same player from a terminal:

```powershell
ffplay -fflags nobuffer -flags low_delay -probesize 32 -analyzeduration 0 -framedrop -sync ext -f h264 -vf "setpts=0,setdar=4/3" tcp://127.0.0.1:5573
```

Several players may connect at once. Each one starts at the next key picture, at most half a second
after it connects.

## Recording on the goggles at the same time

The goggles have one hardware H.264 encoder, and Clean Feed uses it.

- **MP4** recording and Clean Feed do not run together. The app refuses the second one and says why.
- **AVI** does not use that encoder, so the app allows it while Clean Feed is on, and the goggles' record
  button falls back to it. But the goggles record to the SD card only, and with the USB cable in they hand
  the card to the PC (seen on N3). So expect **no recording on the goggles** while Clean Feed is on. It has
  not been tried with a card.

## Limitations

While Clean Feed is on:

- **Expect no recording on the goggles,** neither MP4 nor AVI (see above). Record on the PC instead.
- **Fewer pictures may reach the PC than the goggles show.** With Low Latency off, 48 to 60 of 60 pictures
  a second were sent on the bench (N3, 2026-12-22 and 23). The goggles' own screen stayed at 60.
- **It costs the goggles a little time.** The picture left for the goggles' screen about 0.4 ms later with Low Latency
  off, and less than 0.1 ms later in Standard and Ultra (N3, Dual, 2026-12-25).
- **The PC picture is later than the goggles' picture:** about 34 ms in the app's preview (240 fps film), and an OBS
  Media Source adds 0.1 to 1 s. Do not fly by the PC screen.
- **It is the received picture:** 640 columns, no sound, no menu or HUD. Noise and lost sync show as they are.
- **The app has to be running,** because it brings the picture over USB. It can be minimised. Closing it ends the
  feed and completes a recording.
- **A change between NTSC and PAL interrupts it** for a few seconds, while the goggles restart their encoder. A lost
  signal, a channel change, a channel scan and the picture preset do not: the PC shows noise, or the last picture,
  until the camera is back.
- **It needs a camera picture to start.** The size and rate come from the camera.
- **PAL, a change to another camera, and lost signals were tested on a PC only,** with generated signals (2026-12-22).

## Messages

| Message | What to do |
|---|---|
| *Analog isn't running. Start Analog first.* | Start Analog on the Analog page or in the goggles. |
| *The goggles are recording to MP4, and that uses the same encoder.* | Stop the recording, or set the format to AVI. |
| *The Analog files on the goggles are older than this app.* | Click **Update now** on the Analog page. |
| *The goggles receive no camera picture.* | Check the channel and the transmitter, then start Clean Feed again. If it was on already, it goes on by itself. |
| *Port 5573 on this PC is in use.* | Close the other program that uses the port (an older player window, for example). |
| *Clean Feed is waiting* | The text says for what: the cable, Analog or a camera picture. It goes on by itself. |
| *The disk is almost full.* | The recording ended and is saved. Free some space, or move older clips away. |
| *The disk was too slow at times, so pictures are missing.* | The disk stood still for about a minute. Close programs that use it heavily. |

## How it works

- `device/analog-sdr/n3_feed.h` turns the receiver's picture into NV12 at its own size, and
  `n3_avc.h` (the MP4 recorder's worker, in its `--avc-stream` mode, process `n3_feed`) encodes it.
- `device/analog-sdr/n3_stream.h` offers the stream on the goggles' loopback, port 5573. It never waits
  for the PC: a reader that falls more than 512 KB behind loses pictures until the next key picture.
- The app runs `adb forward` and relays the stream (`src/openn3display/cleanfeed.py`) to every player
  that connects to port 5573 on this PC. Nothing listens on the network.
- When the goggles' end stops, the app starts it again as soon as Analog runs, every 3 seconds at most. The relay
  keeps its players meanwhile and gives them the new stream from its first key picture, with its own headers.
- The recording (`src/openn3display/feedrecord.py`) takes the pictures from the relay into a queue; a thread of
  its own writes them, so the disk never holds up the relay. The stream has no clock: each picture gets the
  place on an even 59.94 or 50 a second grid that fits its arrival, and pictures that arrive together after a
  hold-up go back to the places before it. The file grows by fragments of half a second and gets an ordinary
  index at the end.
- The worker ends by itself after 30 seconds without a reader or 10 seconds without anything from the
  receiver, so a pulled cable leaves nothing running. It reports in `/data/local/tmp/odji/feed.status`:
  `feed_taken` pictures copied from the receiver, `feed_missed` published but not taken, `feed_queue_full` of
  those because the encoder loop was behind.
