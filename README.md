# apv
This filter decodes APV (Advanced Professional Video, RFC 9924), the recording codec of recent Samsung phones, with OpenAPV: 4:0:0, 4:2:2 or 4:4:4, 10 to 16 bits, to YUV 4:2:0, 8 bits, from MP4 and QuickTime files or from raw .apv streams. The alpha channel is dropped.

## What it does

In APV every picture is coded alone, in tiles. `apvdec` decodes the main frame of
each access unit; the frames that may come with it (preview, depth, another view)
are left out. `apvdmx` cuts raw `.apv` streams, which do not say their frame
rate: 30 pictures per second.

| Files | Name |
|---|---|
| MP4, QuickTime | `with="isobmff_1;apv_1;mp4mx_1;libx264_1"` |
| raw `.apv` | `with="apv_1;mp4mx_1;libx264_1"` |

[OpenAPV](https://github.com/AcademySoftwareFoundation/openapv) is by Samsung
Electronics, now at the Academy Software Foundation. Licence: BSD-3-Clause. Its
encoder is not in this module.

## Verification

| Signals | Against | Result |
|---|---|---|
| 9 conformance streams of OpenAPV and 2 of our own, 4:0:0 and 4:2:2, 10 and 12 bits | the decoder of ffmpeg | every sample is the same, before the reduction to 8 bits and 4:2:0 |
| 96,000 damaged access units | address and undefined behaviour sanitizers | no error |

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

Once built, you can use and distribute apv_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
