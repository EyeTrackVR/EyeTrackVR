#!/usr/bin/env bash
# The libraries that Ubuntu's packages are no good for, small and pinned: deps.sh PREFIX [step...]
# Ubuntu's OpenCV and libcurl bring over 200 libraries (GDAL, x264, Kerberos), and an old copy of a common library breaks
# the system's own graphics drivers in our process. So OpenCV, libcurl, OpenSSL and libsodium go into the program. FFmpeg
# stays a set of shared libraries, as its license (LGPL) wants
set -euo pipefail

PREFIX="${1:?prefix required}"
shift
STEPS=("$@")
[ ${#STEPS[@]} -gt 0 ] || STEPS=(sodium curl ffmpeg opencv)
JOBS="${ETVR_JOBS:-$(nproc)}"
WORK="$PREFIX/work"

# Everything is built again when this script or a compiler or library it uses changes
KEY="$({ tr -d '\r' < "${BASH_SOURCE[0]}"; dpkg-query -W g++ libssl-dev libsodium-dev zlib1g-dev; } | sha256sum | cut -d' ' -f1)"
if [ "$(cat "$PREFIX/.key" 2>/dev/null)" != "$KEY" ]; then
    rm -rf "${PREFIX:?}"
    mkdir -p "$PREFIX/lib/pkgconfig" "$PREFIX/include"
    echo "$KEY" > "$PREFIX/.key"
fi

# unpack NAME URL SHA256: into $WORK/NAME
unpack() {
    local archive="$WORK/$1.archive"
    mkdir -p "$WORK"
    curl -fsSL --retry 3 -o "$archive" "$2"
    echo "$3  $archive" | sha256sum -c --quiet -
    rm -rf "${WORK:?}/$1"
    mkdir "$WORK/$1"
    tar -xf "$archive" -C "$WORK/$1" --strip-components=1 --no-same-owner
    rm "$archive"
}

notice() {  # NAME FILE
    install -D -m 0644 "$2" "$PREFIX/licenses/$1/$(basename "$2")"
}

cmake_install() {  # NAME FLAG...
    local name="$1"
    shift
    cmake -S "$WORK/$name" -B "$WORK/$name-build" -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_PREFIX_PATH="$PREFIX" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@"
    cmake --build "$WORK/$name-build" -j "$JOBS"
    cmake --install "$WORK/$name-build" >/dev/null
}

build_sodium() {  # Ubuntu's static library, alone in a folder so that the linker can't pick the shared one
    local libdir
    libdir="$(pkg-config --variable=libdir libsodium)"
    cp "$libdir/libsodium.a" "$PREFIX/lib/"
    cp -r /usr/include/sodium.h /usr/include/sodium "$PREFIX/include/"
    sed -e "s|^prefix=.*|prefix=$PREFIX|" -e 's|^libdir=.*|libdir=${prefix}/lib|' -e 's|^includedir=.*|includedir=${prefix}/include|' \
        "$libdir/pkgconfig/libsodium.pc" > "$PREFIX/lib/pkgconfig/libsodium.pc"
    notice libsodium /usr/share/doc/libsodium-dev/copyright
    notice openssl /usr/share/doc/libssl-dev/copyright
    notice zlib /usr/share/doc/zlib1g-dev/copyright
}

build_curl() {
    unpack curl https://github.com/curl/curl/releases/download/curl-8_24_0/curl-8.24.0.tar.xz \
        fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
    cmake_install curl -DBUILD_CURL_EXE=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF \
        -DBUILD_TESTING=OFF -DHTTP_ONLY=ON -DCURL_USE_OPENSSL=ON -DOPENSSL_USE_STATIC_LIBS=ON -DZLIB_USE_STATIC_LIBS=ON \
        -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF
    notice curl "$WORK/curl/COPYING"
}

build_ffmpeg() {  # network cameras and video files; mpeg4 and mjpeg write the recordings
    # Without zlib: Ubuntu's static one can't go into a shared library on x86_64
    unpack ffmpeg https://ffmpeg.org/releases/ffmpeg-7.1.6.tar.xz d1406dea139dba8b99409d78222272fe25fe30cc5dad7e11c70874f45e4ed17f
    # Its random numbers would bring a copy of OpenSSL into libavutil, only for a system without /dev/urandom
    sed -i 's/CONFIG_OPENSSL/0/' "$WORK/ffmpeg/libavutil/random_seed.c"
    # Only static libraries in here: the linker takes a shared OpenSSL first where both are
    local static="$WORK/static"
    mkdir -p "$static"
    cp "$(pkg-config --variable=libdir openssl)"/lib{ssl,crypto}.a "$static/"
    (
        cd "$WORK/ffmpeg"
        ./configure --prefix="$PREFIX" --enable-shared --disable-static --disable-programs --disable-doc --disable-debug \
            --disable-autodetect --enable-version3 --enable-openssl --pkg-config-flags=--static \
            --extra-ldflags="-L$static" --extra-ldsoflags=-Wl,--exclude-libs,ALL \
            --disable-avdevice --disable-avfilter --disable-postproc --disable-swresample --disable-hwaccels \
            --disable-encoders --enable-encoder=mpeg4,mjpeg --disable-muxers --enable-muxer=avi,mp4,mov \
            --disable-decoders --enable-decoder="$(tr -s ' \n' ',' <<< "flv h261 h263 h263i h263p h264 hevc
                huffyuv ffv1 ffvhuff mjpeg mjpegb mpeg1video mpeg2video mpeg4 mpegvideo msmpeg4v1 msmpeg4v2 msmpeg4v3
                prores rawvideo svq3 theora utvideo vc1 vp6 vp6f vp8 vp9 wmv1 wmv2 wmv3" | sed 's/,$//')"
        make -j "$JOBS"
        make install >/dev/null
    )
    notice ffmpeg "$WORK/ffmpeg/COPYING.LGPLv3"
}

build_opencv() {  # the version of the Python app's wheel
    unpack opencv https://github.com/opencv/opencv/archive/refs/tags/4.14.0.tar.gz \
        ee8fb9b30eb60850431b4656447080e3737b56e45719c92b67f245950609f86e
    # IPP and KleidiCV would be downloaded while configuring
    PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" cmake_install opencv -DBUILD_LIST=core,imgproc,imgcodecs,videoio \
        -DBUILD_TESTS=OFF -DBUILD_PERF_TESTS=OFF -DBUILD_EXAMPLES=OFF -DBUILD_opencv_apps=OFF -DBUILD_JAVA=OFF \
        -DBUILD_opencv_python3=OFF -DOPENCV_GENERATE_PKGCONFIG=OFF -DBUILD_ZLIB=ON -DBUILD_JPEG=ON -DBUILD_PNG=ON \
        -DWITH_FFMPEG=ON -DOPENCV_FFMPEG_SKIP_BUILD_CHECK=ON -DWITH_V4L=ON -DWITH_GSTREAMER=OFF -DWITH_1394=OFF -DWITH_OBSENSOR=OFF \
        -DWITH_OPENCL=OFF -DWITH_LAPACK=OFF -DWITH_EIGEN=OFF -DWITH_IPP=OFF -DWITH_KLEIDICV=OFF -DWITH_ITT=OFF -DWITH_ADE=OFF \
        -DWITH_PROTOBUF=OFF -DWITH_FLATBUFFERS=OFF -DWITH_VA=OFF -DWITH_VA_INTEL=OFF -DWITH_OPENEXR=OFF -DWITH_TIFF=OFF \
        -DWITH_WEBP=OFF -DWITH_AVIF=OFF -DWITH_JASPER=OFF -DWITH_OPENJPEG=OFF -DWITH_IMGCODEC_HDR=OFF
    mkdir -p "$PREFIX/include/opencv4/etvr-jpeg"
    cp "$WORK/opencv/3rdparty/libjpeg-turbo/src/"{jpeglib,jmorecfg,jerror}.h \
        "$WORK/opencv-build/3rdparty/libjpeg-turbo/jconfig.h" "$PREFIX/include/opencv4/etvr-jpeg/"
    notice opencv "$WORK/opencv/LICENSE"
    cp "$PREFIX"/share/licenses/opencv4/* "$PREFIX/licenses/opencv/"  # what it links in: libjpeg-turbo, libpng, zlib
}

for step in "${STEPS[@]}"; do
    [ ! -f "$PREFIX/.done-$step" ] || continue
    echo "[deps] $step"
    "build_$step"
    touch "$PREFIX/.done-$step"
done
rm -rf "$WORK"
