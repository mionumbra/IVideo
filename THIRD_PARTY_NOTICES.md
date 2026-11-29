# Third-Party Notices

## FFmpeg

IVideo uses FFmpeg for media demuxing, decoding, and pixel conversion.

FFmpeg is a separate project and is not covered by IVideo's MIT License. FFmpeg is available under LGPL 2.1 or later, with optional components and build configurations that may cause GPL terms to apply.

This repository does not distribute FFmpeg SDK binaries. Anyone distributing IVideo together with FFmpeg is responsible for complying with the license terms of the exact FFmpeg build being shipped.

The included minimal build helpers explicitly disable GPL, version-3-only, and nonfree components, but static linking still requires attention to LGPL relinking requirements. A distributor should provide the applicable notices, corresponding FFmpeg source and build configuration, plus relinkable application object files or another compliant relinking mechanism for the exact shipped binary. This is not legal advice; review the FFmpeg legal guidance for the release.

### Shipped static builds

The default Windows (`IVideo.dll`) and Android (`libIVideo.so`) release binaries embed
a minimal static FFmpeg build (currently FFmpeg n8.0.3) instead of shipping separate
`libav*.dll` / `libav*.so` files. The exact configuration is reproducible from this
repository and is kept GPL-free:

* Windows: `vendor/ffmpeg/build_windows_minimal.ps1` (LGPL FFmpeg, D3D11VA enabled,
  `--disable-gpl --disable-version3 --disable-nonfree`).
* Android: `vendor/ffmpeg/build_android_minimal.ps1 -Profile mobile` (same license
  flags; mov/matroska demuxers, h264/hevc/vp8/vp9 decoders, file protocol only).

When distributing a binary that embeds static FFmpeg, also provide: the FFmpeg source
version and the configure command lines used, this notice file, and a relinking path
for the LGPL components (the build scripts plus the IVideo extension sources are
sufficient to rebuild the combined binary; keep a copy of the FFmpeg sources and the
build environment available on request).

FFmpeg project: https://ffmpeg.org/
FFmpeg legal information: https://ffmpeg.org/legal.html
