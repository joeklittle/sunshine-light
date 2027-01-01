<h1 align="center">Sunshine Light</h1>

<p align="center">
  <b>Encodes 4K HDR at 144 fps with AMD's "quality" preset, at least on the one card it was tested with.</b><br>
  One video encoder is too slow for that. Some AMD cards have two, so here both work on the same picture.
</p>

> [!IMPORTANT]
> This is an **unofficial, experimental** version of [Sunshine](https://github.com/SunshineStream/Sunshine) for AMD cards on
> Windows. It isn't affiliated with the Sunshine project or LizardByte, and there is no support for it. **Please don't report
> problems with it to them.** If you just want to stream games, take [the official release](https://github.com/SunshineStream/Sunshine/releases/latest).

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../light/images/speed-dark.svg">
  <img alt="Bar chart: of 144 new frames per second, this many get through. Card 80% busy: normal Sunshine 59, lighter with one unit 87, both units 144. Light load: 82, 89 and 144." src="../light/images/speed-light.svg">
</picture>

## What is different

- **Both video units encode every picture**, one half each. AMD's own switch for that had no effect on the tested card. The
  result is one ordinary HEVC stream, only with more slices than usual.
- **One copy less.** Desktop frames are converted right into the encoder's input instead of being copied first. The encoder
  gets the same picture, bit for bit.
- **No statistics that nobody reads.** FFmpeg asks AMD's encoder for them with every picture, and Sunshine never looks at them.

The last two also help with other sizes and formats on AMD cards. Together they cut the time that a 4K frame costs in the part of
the card that draws your game from 0.53 to 0.20 ms (at 60 fps).

With the card 80% busy (bold: at least 99.5% of the frames got through):

| New frames per second | Normal Sunshine | Lighter, one unit | Both units |
|---|---|---|---|
| 60 | 58 fps, 22 ms | **60 fps, 13 ms** | **60 fps, 9 ms** |
| 100 | 55 fps, 23 ms | 88 fps, 17 ms | **100 fps, 9 ms** |
| 120 | 58 fps, 22 ms | 85 fps, 16 ms | **120 fps, 9 ms** |
| 144 | 59 fps, 20 ms | 87 fps, 15 ms | **144 fps, 9 ms** |

"Normal Sunshine" is its usual way from the same version (v2026.914.233613) inside the same test program. The delay goes from the
new desktop frame to the encoded one. [All measurements](../light/README.md#measurements)

## How it works

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../light/images/how-it-works-dark.svg">
  <img alt="The desktop frame is divided at a seam. Each video unit encodes its half and a few more rows. After every picture, both swap the lines at the seam in their reference pictures. The slices are joined into one ordinary HEVC picture." src="../light/images/how-it-works-light.svg">
</picture>

Left alone, the two halves would drift apart at the seam, because each encoder predicts the next picture from its own version of
the last one, while the viewer has the other encoder's version beyond the seam. So after every picture, both get these lines from
each other, in 0.2 ms. That way they always predict from exactly what the viewer sees. Almost 10,000 pictures were compared
after decoding, with movements of up to 600 lines per picture across the seam, and every pixel was right.

[How it works in detail](../light/README.md)

## What you should know first

- **It relies on memory that AMD doesn't document.** Every start of a stream therefore tests it with three pictures. If anything
  isn't as expected, for example after a driver update, Sunshine goes on with one unit as usual.
- **It was tested with one card and one version of AMD's driver.** Other cards whose encoder reports two hardware instances might
  work, but nobody has tried.
- **It wasn't tested in a real game yet**, nor with a Moonlight client, a completely busy card or for hours. All speeds come from
  a test program that feeds moving game pictures into Sunshine's own code while another program keeps the card busy.
- **Not all of Sunshine's own tests were run.** 406 of 638 ran and passed. The others were left out, because many of them move the
  mouse, play sound or open network ports. The two new switches on the settings page weren't tried in a browser, and nobody has
  followed the build instructions below from beginning to end yet.
- **Both units are only used for HEVC with 10 bits (HDR) at 3840x2160**, and not together with AMF's pre-analysis. Everything else
  uses one unit.
- **Very fast turns lose some quality**, because the picture has to consist of 13 slices, or 32 above 100 fps.
  [How much](../light/README.md#what-slices-cost)
- **It was written and tested by an AI**, Claude from Anthropic, at the request of the owner of this repository. No human
  expert has reviewed the code yet. If you are one: have fun.

## Try it

There is no ready-made download, so you have to build it. That works like building Sunshine itself
([instructions](../docs/building.md), "Windows", UCRT64), only from this repository:

```bash
git clone --recurse-submodules -b light https://github.com/joeklittle/sunshine-light.git
cd sunshine-light
export BRANCH=light BUILD_VERSION=v2026.914.233613 COMMIT=$(git rev-parse HEAD)
cmake -B build -G Ninja -S . -DBUILD_DOCS=OFF -DBUILD_TESTS=OFF \
  -DSUNSHINE_PUBLISHER_NAME="Sunshine Light (unofficial)" \
  -DSUNSHINE_PUBLISHER_WEBSITE="https://github.com/joeklittle/sunshine-light" \
  -DSUNSHINE_PUBLISHER_ISSUE_URL="https://github.com/joeklittle/sunshine-light"
python light/no-statistics.py build/_deps/ffmpeg/lib/libavcodec.a   # any Python 3, or leave it out
ninja -C build
```

Then stop Sunshine v2026.914.233613, keep copies of its `sunshine.exe` and its folder `assets\web`, and replace them with
`build\sunshine.exe` and `build\assets\web`. Your settings and paired devices stay.

1. In Sunshine's settings, set "AMF Quality" to "quality".
2. In Moonlight, choose 4K, HEVC and HDR.
3. Start a stream and look into Sunshine's log. It should say
   `Encoding with both video units of the card, 13 slices per picture` (32 slices above 100 fps).

Both changes can be switched off on the settings page under "AMD AMF Encoder", or in `sunshine.conf` with
`amd_two_units = disabled` and `amd_direct_convert = disabled`.

## License and credits

Sunshine is made by [LizardByte and its contributors](https://github.com/SunshineStream/Sunshine/graphs/contributors). This is a
modified version of Sunshine v2026.914.233613, changed in December 2026, and released under the same license, the
[GNU General Public License v3.0](../LICENSE). It comes without any warranty. The
[changes](https://github.com/joeklittle/sunshine-light/compare/63d35f702ee9e362e43263742981836ec0710384...light) are the commits on
top of that version. Sunshine's own description is in [README.md](../README.md).
