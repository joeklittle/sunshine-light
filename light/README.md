# How Sunshine Light works

Three changes on top of Sunshine v2026.914.233613. Each of them can be switched off or left out.

| | What | Where |
|---|---|---|
| 1 | [Both video units of the card encode one picture](#1-two-video-units-one-picture) | `src/platform/windows/amf_split.h`, `amf_split.cpp` |
| 2 | [Desktop frames are converted right into the encoder's input](#2-conversion-without-the-copy) | `src/platform/windows/display_vram.cpp`, `display.h` |
| 3 | [No statistics that nobody reads](#3-no-statistics) | [`no-statistics.py`](no-statistics.py) |

All numbers on this page were measured in December 2026 with one AMD card and one version of its driver. Unless stated otherwise:
HEVC Main 10, 3840x2160, HDR, AMF's preset "quality", 119 Mbit/s, at most 3,000,000 bits per picture (`amd_max_au_size`), and a
client that asks for one slice and one reference frame. That was the same for all versions. Sunshine's own defaults are the preset
"balanced" and no limit for the size of a picture.

## 1. Two video units, one picture

### The limit

One video unit needs about 11 ms for such a picture, so it can't do more than about 90 a second. The time depends on the
size only: about 1 ms, and 0.3 ms for each of the 34 rows of 64 lines. What the picture shows and the number of slices make
no difference.

The tested card has two of these units (`HevcNumOfHwInstances` says 2), and each one is as fast while the other one works as it is
alone. But AMD's switch for using them for one stream, `HevcMultiHwInstanceEncode`, does nothing there. It is accepted, and then
the speed is the same and so is every byte of the result. It may work on other cards, that wasn't tried.

What does work is choosing the unit for an encoder (`AMF_VIDEO_ENCODER_HEVC_INSTANCE_INDEX`). So there are two encoders, one
per unit, and each one gets its half of every picture.

### Dividing the picture

Each unit encodes its half and some rows beyond the seam. Those rows aren't sent, but two things make them necessary:

- **Motion.** Blocks at the seam are often predicted from lines beyond it. Where an encoder's picture ends, HEVC goes on with
  copies of the last line, but the viewer's decoder has the real picture at that place. The difference would grow with every
  picture.
- **Addresses.** Every slice says where it begins, with as many bits as the number of blocks in the picture needs. 4K has
  34 x 60 = 2,040 blocks of 64x64, which takes 11 bits. So each part has to have more than 1,024 blocks, and 18 rows
  are the fewest possible.

AMD's encoder makes all slices of a part equal, and only whole slices can be left out. So the seam has to be between two
slices in both parts. Two layouts are used, chosen by the frame rate of the stream:

| | up to 100 fps | above 100 fps |
|---|---|---|
| Unit 1 encodes | rows 1 to 20 | rows 1 to 18 |
| Unit 1 sends | rows 1 to 18, 9 slices | rows 1 to 17, 15 slices |
| Unit 2 encodes | rows 15 to 34 | rows 17 to 34 |
| Unit 2 sends | rows 19 to 34, 4 slices | rows 18 to 34, 17 slices |
| Slices per picture | 13 | 32 |
| Lines exchanged on each side of the seam | 128 | 64 |
| Gives out under the test load at | about 132 fps | about 150 fps |

### Joining the parts

Both encoders get the same settings, so their parameter sets only differ in the height. One picture is made of

- the parameter sets and the HDR metadata of unit 1, with the height changed to that of the whole picture,
- all slices that are sent. In each slice header, the address changes from the place in the part to the place in the picture.
  It has the same number of bits, so everything behind it stays where it is.

Nothing is decoded or encoded again. This only works if the slices don't depend on each other: no filters across slices, no
motion taken over from the picture before, no dependent slices. The code reads the parameter sets and the slice headers bit by
bit and doesn't join anything that looks different from what it knows.

### The same picture on both sides of the seam

Both units encode the rows around the seam, each one a bit differently, but the viewer only gets one version of each row. For
both encoders to predict from what the viewer really has, the lines at the seam are exchanged after every picture, in the
encoders' reference pictures: the ones above the seam go from unit 1 to unit 2, the ones below it from unit 2 to unit 1.

AMD's official way to get at the reference pictures (`HevcPicTransferMode`) gave black ones with 10 bits. But the encoders keep
them in ordinary Direct3D 11 buffers of the device they are given. While the encoders are created, this one device object gets a
copy of its function table with another `CreateBuffer`, a vtable hook. It recognizes the two buffers by their size and adds the
flag that makes them shareable. No code of AMD or Windows is changed. Inside are two reference pictures that are used in turns,
without compression: blocks of 8x8 values of brightness or 8x8 pairs of colour values, 12 bits per value, one row of blocks after
the other.

The copies run in a Direct3D 12 queue for copies and take about 0.2 ms. With Direct3D 11 they had to wait in the queue for
drawing until the card had finished the current piece of the other program's work, 2.7 ms on average under the test load.

64 lines are enough. All pictures were right with that, whatever the movement, so this encoder doesn't seem to search further up
or down.

### The test at every start

**None of this memory is documented by AMD, and any driver can change it.** So every start of a stream encodes three test
pictures first, which takes about 0.2 seconds, longer on a busy card (0.6 was the longest). Both units are only used if

- the card says that it has two units,
- exactly one buffer of the expected size was created for each encoder,
- both encoders have the same lines around the seam after the exchange, and these look like the test picture,
- the parts can be joined.

If anything isn't as expected, or an encoder fails later, Sunshine goes on with its usual encoder and one unit until it is
restarted. What isn't noticed is memory that is right during the test and wrong later. You would see that as errors around the
middle of the picture that stay until the next key frame.

### Two rate controls

Each encoder has a rate control of its own. Its share of the bitrate follows from how difficult its half of the picture is,
so that both halves get the same quality. The encoders also get a little more for the rows that aren't sent. The stream then
has the size it has with one encoder.

### What slices cost

Clients with a hardware decoder typically ask for one slice per picture. With two encoders that isn't possible. AMD's search
for motion seems to rely on what it found in the neighbourhood and to begin anew in every slice. That costs quality when the
picture moves by more than about 64 points per frame.

Three game pictures, moved sideways behind a part that stands still. PSNR of the brightness in dB, mean of the three, by speed in
points per second:

| | 1,500 | 3,000 | 5,000 | 7,000 | 9,000 | 12,000 | 18,000 |
|---|---|---|---|---|---|---|---|
| One unit, 1 slice, 85 fps (all it can do under load) | 52.2 | 52.6 | 52.2 | 51.3 | 51.2 | 43.2 | 42.6 |
| One unit, 1 slice, 100 fps (too slow for that, for comparison) | 51.8 | 51.5 | 51.3 | 50.6 | 50.4 | 46.1 | 41.6 |
| Both units, 13 slices, 100 fps | 51.9 | 51.6 | 51.4 | 49.2 | 48.8 | 42.6 | 41.6 |
| Both units, 13 slices, 120 fps | 50.8 | 50.7 | 50.8 | 49.8 | 49.2 | 42.7 | 40.6 |
| Both units, 32 slices, 120 fps | 50.9 | 50.6 | 50.7 | 48.7 | 48.3 | 41.9 | 40.8 |

Calm pictures and normal turns lose nothing. At 7,000 to 9,000 points per second, which is about two screen widths, 13 slices
cost 0.8 to 2.6 dB compared with one slice, and 32 slices another 0.5 to 1.6 (range of the three pictures). At 12,000 it is most,
3.5 dB on average for 13 slices at 100 fps, and at 18,000 there is no difference any more.

In the first 50 ms of a stream the quality is lower than with one unit, because the rate control still remembers the test
pictures. Later key frames recover at once.

## 2. Conversion without the copy

Normally Sunshine copies every desktop frame into a shared texture, and then the encoder's device converts the copy into P010 or
NV12. Now the capture device converts the desktop frame right into a shared texture that the encoder takes, or into two of them
if both units are used. A shared fence tells when a frame is complete.

This happens if the card is from AMD, Sunshine captures with Desktop Duplication (the default, not Windows.Graphics.Capture),
there is exactly one viewer and the mouse pointer doesn't have to be drawn into the picture. In all other cases Sunshine works as
before, and it can change from one way to the other in the middle of a stream. The encoder gets the same picture bit for bit,
which was checked in 7 combinations of size, HDR, SDR and pointer.

Using one single device for everything would look simpler, but while the capture thread waits for the next desktop frame, every
call to the same device from another thread is blocked.

## 3. No statistics

FFmpeg asks AMD's encoder for statistics with every picture and makes an average quality number of them, which Sunshine never
reads. That costs 0.15 ms per picture in the part of the card that draws games, whatever the size of the picture. FFmpeg has no
option for it, so [`no-statistics.py`](no-statistics.py) changes the name of that request in the finished library. The encoded
data stays the same byte for byte.

With both units FFmpeg's encoder isn't used at all, so this only matters for everything else.

Changes 2 and 3 together reduce the time in the part of the card that draws games from 0.53 to 0.20 ms per picture (at 60 fps
under the load described below).

## Measurements

[`bench`](bench/README.md) runs Sunshine's own code for capture, conversion and encoding without a network. Moving game pictures
take the place of the desktop, so that the refresh rate of the screen doesn't matter. At the same time another program draws in
pieces of 4 ms and keeps the card 80% busy. **That isn't a game.** In a real one the card is usually fuller, and how long its
pieces of work are isn't known here.

"Normal Sunshine" is Sunshine's usual way (copy, conversion, FFmpeg's encoder with statistics) in the same program. "Lighter, one
unit" has changes 2 and 3. The delay is the average time from the new desktop frame to the encoded one. Bold means that at least
99.5% of the frames got through. The first table shows the means of two to four runs of 5 to 20 seconds, the second one a single
run.

Card 80% busy:

| New frames per second | Normal Sunshine | Lighter, one unit | Both units |
|---|---|---|---|
| 60 | 58 fps, 22 ms | **60 fps, 13 ms** | **60 fps, 9 ms** |
| 100 | 55 fps, 23 ms | 88 fps, 17 ms | **100 fps, 9 ms** |
| 120 | 58 fps, 22 ms | 85 fps, 16 ms | **120 fps, 9 ms** |
| 144 | 59 fps, 20 ms | 87 fps, 15 ms | **144 fps, 9 ms** |

Light load. Another program keeps the card 50% busy with tiny pieces of work, so that its clock stays up:

| New frames per second | Normal Sunshine | Lighter, one unit | Both units |
|---|---|---|---|
| 144 | 82 fps, 16 ms | 89 fps, 15 ms | **144 fps, 7 ms** |

Normal Sunshine falls so far behind under load because its steps wait for each other. The copy, the conversion and the
statistics all have to queue behind the other program's drawing, for every single frame.

More about the version with both units:

- 30 seconds at 120 fps: 120.0 sent, delay 8.7 ms (median), 99% below 11.1. 30 seconds at 144 fps: 144.0, 9.6 ms, 11.4. Three
  more runs of 20 seconds at 144: 143.6, 143.8 and 143.9.
- At 150 new frames per second 150.0 got through in three runs, at 156 it was 146 to 149. That is the limit under this load.
- If the other program draws in pieces of 8 ms: 119.9 of 120, but only 129 of 144. With pieces that take longer than a frame may
  take, frames get lost (114 of 120), because the conversion of the colours has to wait behind them.
- Six other runs aren't part of the tables, because the load didn't keep running. In two of them the test program stopped it
  itself, since the card went over its limit for power or heat. For the others the reason isn't known. The clock of the card fell
  then, and 110 of 120, 120 to 138 of 144 (three runs), 135 of 150 and 127 of 156 got through.
- Time in the part of the card that draws games: 0.21 to 0.22 ms per frame.

**Is every picture right?** For 9,982 pictures, what ffmpeg decoded was compared with what the encoders have as their reference
picture, pixel by pixel. All were equal: movements up, down and sideways by up to 600 lines per picture, hard cuts, key frames in
the middle, with and without deblocking, with both layouts and under load. Wrong lines that were put there on purpose were noticed.
A card that gets reset in the middle of a stream, encoders that fail at the start or later, a second viewer and a change between
the layouts were tested as well.

**Sunshine's own tests:** 406 of 638 ran and passed, among them the one that tries out the AMD encoder. The others were left out,
because many of them move the mouse, create virtual gamepads, play sound, open network ports, download files or start other
programs.

**Not tested:** a real game, a Moonlight client and its decoder with 13 or 32 slices, a card that is completely busy, hours of
streaming, other cards, other drivers.

Two more things to know:

- AMD's library loses 240 bytes with every picture, about 100 MB per hour at 120 fps. They come back when the stream ends.
- The stream says that it is HEVC level 5.2, also at 144 fps. On paper that level ends at 128 fps in 4K, but it's what AMD's
  encoder chooses by itself above that.

## Tried without success

- AMD's own switch for two units, see above.
- The exchange at the seam with Direct3D 11, see above.
- The colour conversion in a compute queue instead of the one for drawing. Under the test load it has to wait almost as long.
- AMD's pre-analysis against the loss through slices. It doesn't help there and costs 2 ms per picture.

## Files

- [`no-statistics.py`](no-statistics.py): see above
- [`bench`](bench): the test program and how to use it
