#!/usr/bin/env bash
# The libraries of the macOS app, small and pinned: deps.sh PREFIX [step...]
# Homebrew's OpenCV brings over 100 libraries, built for the newest macOS only. So OpenCV and libsodium go into the program,
# and FFmpeg stays a set of shared libraries, as its license (LGPL) wants. libcurl comes with macOS
set -euo pipefail

PREFIX="${1:?prefix required}"
shift
STEPS=("$@")
[ ${#STEPS[@]} -gt 0 ] || STEPS=(sodium ffmpeg opencv)
JOBS="${ETVR_JOBS:-$(sysctl -n hw.ncpu)}"
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:?set by build.sh}"

# Everything is built again when this script, the compiler or the oldest macOS changes
KEY="$({ cat "${BASH_SOURCE[0]}"; cc --version; echo "$MACOSX_DEPLOYMENT_TARGET"; } | shasum -a 256 | cut -d' ' -f1)"
if [ "$(cat "$PREFIX/.key" 2>/dev/null)" != "$KEY" ]; then
    rm -rf "${PREFIX:?}"
    mkdir -p "$PREFIX"
    echo "$KEY" > "$PREFIX/.key"
fi
PREFIX="$(cd "$PREFIX" && pwd)"

# libsodium and FFmpeg can't be built in a path with spaces, and OpenCV puts the path into the app
WORK="$(mktemp -d /tmp/etvr-deps.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

# unpack NAME URL SHA256: into $WORK/NAME
unpack() {
    local archive="$WORK/$1.archive"
    curl -fsSL --retry 3 -o "$archive" "$2"
    echo "$3  $archive" | shasum -a 256 -c -s -
    mkdir "$WORK/$1"
    tar -xf "$archive" -C "$WORK/$1" --strip-components=1 --no-same-owner
    rm "$archive"
}

quiet() {  # NAME COMMAND...: shows the log only when it fails
    local log="$PREFIX/$1.log"
    shift
    "$@" >> "$log" 2>&1 || { tail -40 "$log"; exit 1; }
}

notice() {  # NAME FILE
    mkdir -p "$PREFIX/licenses/$1"
    cp "$2" "$PREFIX/licenses/$1/"
}

build_sodium() {
    unpack sodium https://github.com/jedisct1/libsodium/releases/download/1.0.22-RELEASE/libsodium-1.0.22.tar.gz \
        adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349
    cd "$WORK/sodium"
    quiet sodium ./configure --prefix="$WORK/out" --disable-shared --enable-static --disable-dependency-tracking
    quiet sodium make -j "$JOBS" install
    install_out
    notice libsodium LICENSE
}

build_ffmpeg() {  # network cameras and video files; mpeg4 and mjpeg write the recordings
    unpack ffmpeg https://ffmpeg.org/releases/ffmpeg-7.1.6.tar.xz d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f
    cd "$WORK/ffmpeg"
    # The formats of the Linux build (../linux/deps.sh)
    quiet ffmpeg ./configure --prefix="$WORK/out" --install-name-dir=@rpath --enable-shared --disable-static --disable-programs \
        --disable-doc --disable-debug --disable-autodetect --enable-version3 --enable-securetransport \
        --disable-avdevice --disable-avfilter --disable-postproc --disable-swresample --disable-hwaccels \
        --disable-encoders --enable-encoder=mpeg4,mjpeg --disable-muxers --enable-muxer=avi,mp4,mov \
        --disable-decoders --enable-decoder="$(tr -s ' \n' ',' <<< "flv h261 h263 h263i h263p h264 hevc
            huffyuv ffv1 ffvhuff mjpeg mjpegb mpeg1video mpeg2video mpeg4 mpegvideo msmpeg4v1 msmpeg4v2 msmpeg4v3
            prores rawvideo svq3 theora utvideo vc1 vp6 vp6f vp8 vp9 wmv1 wmv2 wmv3" | sed 's/,$//')"
    quiet ffmpeg make -j "$JOBS"
    quiet ffmpeg make install
    install_out
    notice ffmpeg COPYING.LGPLv3
}

build_opencv() {  # the version of the Python app's wheel
    unpack opencv https://github.com/opencv/opencv/archive/refs/tags/4.14.0.tar.gz \
        ee8fb9b30eb60850431b4656447080e3737b56e45719c92b67f245950609f86e
    # IPP and KleidiCV would be downloaded while configuring. Nothing may be found in Homebrew
    PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig" quiet opencv cmake -S "$WORK/opencv" -B "$WORK/opencv-build" -G Ninja -Wno-dev \
        -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX="$WORK/out" -DCMAKE_PREFIX_PATH="$PREFIX" \
        -DCMAKE_IGNORE_PREFIX_PATH="/opt/homebrew;/usr/local" -DPKG_CONFIG_EXECUTABLE="$(command -v pkg-config)" \
        -DPYTHON_DEFAULT_EXECUTABLE=/usr/bin/python3 \
        -DBUILD_LIST=core,imgproc,imgcodecs,videoio \
        -DBUILD_TESTS=OFF -DBUILD_PERF_TESTS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_opencv_apps=OFF -DBUILD_JAVA=OFF \
        -DBUILD_opencv_python3=OFF -DOPENCV_GENERATE_PKGCONFIG=OFF -DBUILD_ZLIB=ON -DBUILD_JPEG=ON -DBUILD_PNG=ON \
        -DWITH_FFMPEG=ON -DOPENCV_FFMPEG_SKIP_BUILD_CHECK=ON -DWITH_AVFOUNDATION=ON -DWITH_GSTREAMER=OFF -DWITH_1394=OFF \
        -DWITH_OBSENSOR=OFF -DWITH_OPENCL=OFF -DWITH_LAPACK=OFF -DWITH_EIGEN=OFF -DWITH_IPP=OFF -DWITH_KLEIDICV=OFF \
        -DWITH_ITT=OFF -DWITH_ADE=OFF -DWITH_PROTOBUF=OFF -DWITH_FLATBUFFERS=OFF -DWITH_OPENEXR=OFF -DWITH_TIFF=OFF \
        -DWITH_WEBP=OFF -DWITH_AVIF=OFF -DWITH_JASPER=OFF -DWITH_OPENJPEG=OFF -DWITH_IMGCODEC_HDR=OFF
    quiet opencv cmake --build "$WORK/opencv-build" -j "$JOBS"
    quiet opencv cmake --install "$WORK/opencv-build"
    install_out
    mkdir -p "$PREFIX/include/opencv4/etvr-jpeg"
    cp "$WORK/opencv/3rdparty/libjpeg-turbo/src/"{jpeglib,jmorecfg,jerror}.h \
        "$WORK/opencv-build/3rdparty/libjpeg-turbo/jconfig.h" "$PREFIX/include/opencv4/etvr-jpeg/"
    notice opencv "$WORK/opencv/LICENSE"
    cp "$PREFIX"/share/licenses/opencv4/* "$PREFIX/licenses/opencv/"  # what it links in: libjpeg-turbo, libpng, zlib
}

install_out() {
    find "$WORK/out" -name '*.pc' -exec sed -i '' "s|$WORK/out|\${pcfiledir}/../..|g" {} +
    cp -R "$WORK/out/" "$PREFIX/"
    rm -rf "$WORK/out"
}

for step in "${STEPS[@]}"; do
    [ ! -f "$PREFIX/.done-$step" ] || continue
    echo "[deps] $step"
    (set -e; "build_$step")
    touch "$PREFIX/.done-$step"
done
