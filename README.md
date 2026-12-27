# liblcevc
This filter decodes LCEVC (MPEG-5 Part 2) enhancement carried in H.264 or HEVC streams, and outputs the enhanced picture as 8-bit Y'CbCr 4:2:0.

## What it reads

LCEVC (MPEG-5 Part 2, ISO/IEC 23094-2) is an enhancement layer: a base picture, coded by another codec at a lower resolution, is upscaled and corrected by residuals that the LCEVC data carries. Here the base is H.264 or HEVC and the LCEVC data travels inside it - SEI messages (ITU-T T.35 registered user data) or LCEVC NAL units - so the file looks like an ordinary H.264 or HEVC one, and a player that ignores LCEVC shows the base.

The filter, `lcevcdec`, is a link of the chain on the H.264 or HEVC stream that `isobmff_1` reads from an MP4 file. `isobmff` 1.0.20 or later marks the tracks whose first sample carries LCEVC data, and only those come here: another video goes straight to its decoder. The filter sends the base to a decoder of H.264 or HEVC, named in `with`: `libde265_1` for HEVC, `edge264_1` for the common H.264, `ffmpeg-h264_1` for the 10 bits and 4:2:2 ones. It takes its pictures back, extracts and applies the enhancement with V-Nova's LCEVCdec, and outputs the full-resolution picture as 8-bit Y'CbCr 4:2:0: deeper samples are rounded, 4:2:2 and 4:4:4 chroma averaged.

```html
<video is="universal-video_1" src="clip.mp4" using="mm_solver_1.0.18"
       with="isobmff_1;liblcevc_1;libde265_1;mp4mx_1;libx264_1" controls></video>
```

LCEVCdec is built without threads and without SIMD, with small changes (LCEVCdec.patch in the Bevara player's third_parties) so that its C API and CPU pipeline link into a WebAssembly module. On LCEVCdec's own test streams, the decoding gives the output V-Nova expects, byte for byte, natively as in WebAssembly. Its residual decoding needs more than 256 KB of stack, which the solvers provide (5 MB). Only the full solvers (mm_solver_1.0.2 and later) export what the module imports.

The enhanced size is only known from the LCEVC data, after the filter graph has been set up: the filter announces twice the base size, then corrects it before the first picture leaves when the stream upscales differently.

LCEVCdec's licence (BSD-3-Clause-Clear) grants no patent licence, and LCEVC, H.264 and HEVC are covered by essential patents: see LICENCE.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute liblcevc_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
