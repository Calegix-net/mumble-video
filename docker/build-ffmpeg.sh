#!/bin/bash
# Builds the FFmpeg the client links for H.264 screen sharing (src/mumble/H264Codec.cpp): the H.264 decoder,
# swscale for colour conversion, and the hardware H.264 encoders.
#
# Usage: build-ffmpeg.sh linux|windows <prefix>
#   linux:   the full default FFmpeg (no programs, no network, no GPL libraries) with VA-API (Intel, AMD) and
#            NVENC encoders. Not stripped down, because Qt's multimedia plugin in the Linux bundle links the
#            same libraries and needs the rest of them - see the note on `minimal` below.
#   windows: stripped to the H.264 decoder, with NVENC, AMF and Media Foundation encoders (cross-built with
#            MinGW). Media Foundation covers Intel Quick Sync and any other vendor's hardware transform.
#
# NVENC and AMF need only their headers at build time; the drivers that implement them are loaded at
# runtime, so a machine without that vendor's GPU simply fails to open that encoder.
set -euo pipefail

TARGET="${1:?usage: build-ffmpeg.sh linux|windows <prefix>}"
PREFIX="${2:?usage: build-ffmpeg.sh linux|windows <prefix>}"

FFMPEG_VERSION=n8.1.3
NV_CODEC_HEADERS_VERSION=n13.0.19.0
AMF_VERSION=v1.4.36

WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT

git -c advice.detachedHead=false clone -q --depth 1 --branch "${FFMPEG_VERSION}" https://github.com/FFmpeg/FFmpeg.git "${WORK}/ffmpeg"
git -c advice.detachedHead=false clone -q --depth 1 --branch "${NV_CODEC_HEADERS_VERSION}" \
    https://github.com/FFmpeg/nv-codec-headers.git "${WORK}/nv-codec-headers"
make -C "${WORK}/nv-codec-headers" PREFIX="${PREFIX}" install >/dev/null

export PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"

common=(
    --prefix="${PREFIX}"
    --disable-programs --disable-doc --disable-network --disable-autodetect
    --disable-avdevice --disable-avfilter
    --enable-shared --disable-static --enable-pic
    --enable-swscale
    --enable-ffnvcodec --enable-nvenc --enable-encoder=h264_nvenc
)

# Only the Windows build is stripped down to the H.264 decoder. Windows has no Qt FFmpeg multimedia backend
# sharing these libraries, so nothing else needs them.
#
# The Linux bundle (scripts/bundle-linux.sh) ships Qt's FFmpeg multimedia plugin, which links libavformat,
# libswresample and libavcodec by soname and is what finds cameras: it needs the MJPEG decoder a USB camera
# sends, and the demuxers and resamplers around it. With this build stripped down, the plugin's libavformat and
# libswresample still came from the build machine's Fedora FFmpeg, so the bundle held libavcodec, libavutil
# and libswscale from one build and libavformat and libswresample from another - and Qt found no cameras at
# all, though the hardware was fine. Building the full default FFmpeg for Linux makes all five libraries one
# consistent set. The hardware H.264 encoders stay explicit; software encoders that need GPL libraries stay
# off because --disable-autodetect never enables them.
minimal=(
    --disable-everything --disable-avformat --disable-swresample
    --enable-decoder=h264 --enable-parser=h264
)

cd "${WORK}/ffmpeg"

case "${TARGET}" in
    linux)
        ./configure "${common[@]}" --enable-vaapi --enable-libdrm --enable-encoder=h264_vaapi
        ;;
    windows)
        git -c advice.detachedHead=false clone -q --depth 1 --branch "${AMF_VERSION}" \
            https://github.com/GPUOpen-LibrariesAndSDKs/AMF.git "${WORK}/amf"
        mkdir -p "${PREFIX}/include/AMF"
        cp -r "${WORK}/amf/amf/public/include/"* "${PREFIX}/include/AMF/"
        ./configure "${common[@]}" "${minimal[@]}" \
            --arch=x86_64 --target-os=mingw32 --cross-prefix=x86_64-w64-mingw32- --pkg-config=pkg-config \
            --extra-cflags="-I${PREFIX}/include" \
            --enable-mediafoundation --enable-encoder=h264_mf \
            --enable-amf --enable-encoder=h264_amf \
            --enable-d3d11va
        ;;
    *)
        echo "build-ffmpeg.sh: unknown target ${TARGET}" >&2
        exit 1
        ;;
esac

make -j"$(nproc)"
make install
