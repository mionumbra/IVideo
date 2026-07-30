# Third-Party Notices

## FFmpeg

IVideo uses FFmpeg for media demuxing, decoding, and pixel conversion.

FFmpeg is a separate project and is not covered by IVideo's MIT License. FFmpeg is available under LGPL 2.1 or later, with optional components and build configurations that may cause GPL terms to apply.

This repository does not distribute FFmpeg SDK binaries. Anyone distributing IVideo together with FFmpeg is responsible for complying with the license terms of the exact FFmpeg build being shipped.

The included minimal build helpers explicitly disable GPL, version-3-only, and nonfree components, but static linking still requires attention to LGPL relinking requirements. A distributor should provide the applicable notices, corresponding FFmpeg source and build configuration, plus relinkable application object files or another compliant relinking mechanism for the exact shipped binary. This is not legal advice; review the FFmpeg legal guidance for the release.

FFmpeg project: https://ffmpeg.org/
FFmpeg legal information: https://ffmpeg.org/legal.html
