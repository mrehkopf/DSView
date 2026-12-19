#!/usr/bin/env bash
#
# Build DSView.app and a disk image on macOS from Homebrew's packages.
#
#   brew install cmake pkgconf qtbase qtsvg qttools glib libusb fftw boost python@3.13
#   macos/build-app.sh
#
# The app ends up in build-macos/stage/DSView.app, the disk image in
# build-macos/DSView-<version>-macos-<arch>.dmg. The app carries every library
# it uses, Python and its standard library included, so it runs without
# Homebrew. It needs the macOS version it was built on or later, because
# Homebrew builds its libraries for that version.
#
# The app is signed ad hoc, not with an Apple Developer ID, and not notarized.
# A downloaded copy is quarantined: macOS then refuses to open it until the
# user allows it under System Settings > Privacy & Security, or runs
#   xattr -dr com.apple.quarantine /Applications/DSView.app
#
# Environment: BUILD_DIR (default build-macos in the source tree),
# PYTHON_VERSION (default 3.13), JOBS (default: all cores).
#
# Runs with macOS's own bash 3.2.

set -euo pipefail

src=$(cd "$(dirname "$0")/.." && pwd)
build=${BUILD_DIR:-$src/build-macos}
pyver=${PYTHON_VERSION:-3.13}
jobs=${JOBS:-$(sysctl -n hw.ncpu)}

die() { echo "error: $*" >&2; exit 1; }

# grep without -q reads all its input, so no writer dies of SIGPIPE under pipefail.
is_macho() { file -b "$1" | grep 'Mach-O' >/dev/null; }

brew_prefix=$(brew --prefix)
py=$(brew --prefix "python@$pyver")/bin/python$pyver
[ -x "$py" ] || die "no Python $pyver: brew install python@$pyver"

# Homebrew's Python is a framework build; the app embeds that framework.
py_framework=$("$py" -c 'import sysconfig; print(sysconfig.get_config_var("PYTHONFRAMEWORKPREFIX"))')/Python.framework
py_version_dir=$py_framework/Versions/$pyver
[ -f "$py_version_dir/Python" ] || die "no Python framework at $py_framework"
py_include=$("$py" -c 'import sysconfig; print(sysconfig.get_path("include"))')
# The framework's library under a name with an extension, for CMake.
py_library=$py_version_dir/lib/libpython$pyver.dylib
[ -e "$py_library" ] || py_library=$py_version_dir/Python

macdeployqt=$(command -v macdeployqt || echo "$(brew --prefix qttools)/bin/macdeployqt")
[ -x "$macdeployqt" ] || die "no macdeployqt: brew install qttools"

# The offscreen platform plugin, for --headless; macdeployqt only deploys cocoa.
qt_plugins=$( (qtpaths6 --query QT_INSTALL_PLUGINS || qtpaths --query QT_INSTALL_PLUGINS) 2>/dev/null || true)
offscreen=$qt_plugins/platforms/libqoffscreen.dylib
if [ ! -f "$offscreen" ]; then
    offscreen=$(find -L "$brew_prefix/share/qt/plugins" "$(brew --prefix qtbase)/" \
                     -name libqoffscreen.dylib 2>/dev/null | head -n 1 || true)
fi
[ -f "$offscreen" ] || die "no Qt offscreen platform plugin"

version_part() { sed -nE "s/^set\\(DS_VERSION_$1 ([0-9]+)\\)/\\1/p" "$src/CMakeLists.txt"; }
version=$(version_part MAJOR).$(version_part MINOR).$(version_part MICRO)
arch=$(uname -m)
min_macos=$(sw_vers -productVersion | cut -d. -f1).0

echo "== DSView $version for macOS $min_macos+ ($arch), Python $pyver"

#-------------------------------------------------------------------------------
# Build and install into the bundle
#-------------------------------------------------------------------------------
cmake -S "$src" -B "$build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$brew_prefix" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$min_macos" \
    -DPython3_INCLUDE_DIR="$py_include" \
    -DPython3_LIBRARY="$py_library" \
    -DCMAKE_INSTALL_RPATH_USE_LINK_PATH=ON \
    -DCMAKE_INSTALL_PREFIX="$build/stage"
cmake --build "$build" -j "$jobs"

rm -rf "$build/stage"
cmake --install "$build"

app=$build/stage/DSView.app
contents=$app/Contents
[ -x "$contents/MacOS/DSView" ] || die "the install made no $contents/MacOS/DSView"

# What macdeployqt has to resolve
echo "== DSView links:"
otool -L "$contents/MacOS/DSView" | tail -n +2
echo "== DSView run paths:"
otool -l "$contents/MacOS/DSView" | awk '/cmd LC_RPATH/ {getline; getline; print "\t" $2}'

#-------------------------------------------------------------------------------
# Python.framework: its library, Info.plist and standard library, without
# what decoders never use. macdeployqt can't do this: it looks for Homebrew's
# .../Frameworks/Python.framework under .../lib/ instead.
#-------------------------------------------------------------------------------
py_framework_dst=$contents/Frameworks/Python.framework
py_home=$py_framework_dst/Versions/$pyver
py_id=@executable_path/../Frameworks/Python.framework/Versions/$pyver/Python
mkdir -p "$py_home/lib/python$pyver" "$py_home/Resources"
cp "$py_version_dir/Python" "$py_home/Python"
cp "$py_version_dir/Resources/Info.plist" "$py_home/Resources/"
ln -s "$pyver" "$py_framework_dst/Versions/Current"
ln -s Versions/Current/Python "$py_framework_dst/Python"
ln -s Versions/Current/Resources "$py_framework_dst/Resources"
rsync -a \
    --exclude '/test/' --exclude '/idlelib/' --exclude '/tkinter/' \
    --exclude '/turtledemo/' --exclude '/turtle.py' --exclude '/ensurepip/' \
    --exclude '/lib2to3/' --exclude '/pydoc_data/' --exclude '/site-packages' \
    --exclude '/config-*/' --exclude '/__phello__/' \
    --exclude '/lib-dynload/_tkinter*' --exclude '*.opt-1.pyc' --exclude '*.opt-2.pyc' \
    "$py_version_dir/lib/python$pyver/" "$py_home/lib/python$pyver/"

mkdir -p "$contents/PlugIns/platforms"
cp "$offscreen" "$contents/PlugIns/platforms/"

# Homebrew's files are read-only; install_name_tool has to rewrite them.
chmod -R u+w "$app"

# DSView loads the bundled framework. macdeployqt leaves references that
# start with @executable_path alone.
install_name_tool -id "$py_id" "$py_home/Python"
py_ref=$(otool -L "$contents/MacOS/DSView" | awk '/Python\.framework/ {print $1}')
[ -n "$py_ref" ] || die "DSView doesn't link Python.framework"
install_name_tool -change "$py_ref" "$py_id" "$contents/MacOS/DSView"

#-------------------------------------------------------------------------------
# Qt and every other library into Contents/Frameworks
#-------------------------------------------------------------------------------
deploy_args=("-executable=$contents/MacOS/dsview-ctl"
             "-executable=$contents/PlugIns/platforms/libqoffscreen.dylib"
             "-executable=$py_home/Python")
for so in "$py_home/lib/python$pyver/lib-dynload/"*.so; do
    # Extension modules that use Homebrew libraries (OpenSSL, xz, ...)
    if otool -L "$so" | tail -n +2 | grep -e "$brew_prefix" -e '/usr/local/' >/dev/null; then
        deploy_args+=("-executable=$so")
    fi
done

deploy_log=$build/macdeployqt.log
"$macdeployqt" "$app" "${deploy_args[@]}" 2>&1 | tee "$deploy_log"
# On Apple Silicon macdeployqt also signs the app, and that can fail on the
# Python files it doesn't know about. The app is signed and checked below
# anyway, so only its other errors count. Each codesign error is a header
# line plus one line with codesign's output.
deploy_errors=$(awk '/^ERROR: ([Cc]odesign signing|codesign verification) error:/ {skip = 1; next}
                     skip && /^ERROR:/ {skip = 0; next}
                     {skip = 0}
                     /^ERROR/' "$deploy_log")
if [ -n "$deploy_errors" ]; then
    die "macdeployqt reported errors (see above)"
fi

# The smoke test runs offscreen, so it can't notice a missing window, style or
# SVG plugin; without the SVG ones the themed controls are not painted.
for f in Frameworks/QtCore.framework Frameworks/QtSvg.framework \
         "Frameworks/Python.framework/Versions/$pyver/Python" \
         PlugIns/platforms/libqcocoa.dylib PlugIns/styles/libqmacstyle.dylib \
         PlugIns/imageformats/libqsvg.dylib PlugIns/iconengines/libqsvgicon.dylib; do
    [ -e "$contents/$f" ] || die "macdeployqt left out $f"
done

# Links to parts of a framework macdeployqt didn't copy (Headers and such)
# would make codesign fail.
find "$app" -type l ! -exec test -e {} \; -print -delete

#-------------------------------------------------------------------------------
# Decoders compiled now, so Python never writes into the signed bundle
#-------------------------------------------------------------------------------
"$py" -m compileall -q -j 0 "$contents/Resources/decoders" >/dev/null

#-------------------------------------------------------------------------------
# Nothing may load from outside the bundle or the system
#-------------------------------------------------------------------------------
echo "== Checking library references"
# Names outside the bundle and the system
outside() { grep -v -e '^@' -e '^/usr/lib/' -e '^/System/' || true; }
bad=0
while IFS= read -r -d '' f; do
    if ! is_macho "$f"; then
        continue
    fi
    # macdeployqt sometimes copies a library without renaming it (QtDBus).
    id=$(otool -D "$f" | tail -n +2)
    if [ -n "$(printf '%s\n' "$id" | outside)" ]; then
        install_name_tool -id "@executable_path/../${f#"$contents"/}" "$f"
    fi
    # A reference to a library the bundle has: point it there.
    for ref in $(otool -L "$f" | tail -n +2 | awk '{print $1}' | outside); do
        case "$ref" in
            *.framework/*) inside=$(printf '%s\n' "$ref" | sed -E 's#.*/([^/]+\.framework/)#\1#') ;;
            *)             inside=${ref##*/} ;;
        esac
        if [ -e "$contents/Frameworks/$inside" ]; then
            install_name_tool -change "$ref" "@executable_path/../Frameworks/$inside" "$f"
        else
            echo "error: ${f#"$app"/} uses $ref" >&2
            bad=1
        fi
    done
    for rpath in $(otool -l "$f" | awk '/cmd LC_RPATH/ {getline; getline; print $2}'); do
        case "$rpath" in
            @*) ;;
            *)  install_name_tool -delete_rpath "$rpath" "$f" ;;
        esac
    done
done < <(find "$contents" -type f -print0)
[ "$bad" = 0 ] || die "the bundle uses libraries outside it"

#-------------------------------------------------------------------------------
# Ad hoc signature: every binary on its own, then the bundle
#-------------------------------------------------------------------------------
echo "== Signing"
chmod -R u+w "$app"
while IFS= read -r -d '' f; do
    if is_macho "$f"; then
        codesign --force --sign - "$f"
    fi
done < <(find "$contents" -type f \( -perm -u+x -o -name '*.so' -o -name '*.dylib' \) -print0)
codesign --force --deep --sign - "$app"
codesign --verify --deep --strict --verbose=2 "$app"

#-------------------------------------------------------------------------------
# Disk image with the app and a link to /Applications
#-------------------------------------------------------------------------------
echo "== Disk image"
dmg=$build/DSView-$version-macos-$arch.dmg
dmg_root=$build/dmg
rm -rf "$dmg_root" "$dmg"
mkdir -p "$dmg_root"
ditto "$app" "$dmg_root/DSView.app"
ln -s /Applications "$dmg_root/Applications"

# hdiutil sometimes fails with "Resource busy" on a busy machine.
for attempt in 1 2 3; do
    if hdiutil create -volname "DSView $version" -srcfolder "$dmg_root" \
                      -fs HFS+ -format UDZO -ov "$dmg"; then
        break
    fi
    [ "$attempt" = 3 ] && die "hdiutil failed"
    sleep 5
done

echo "== Done"
echo "App:        $app"
echo "Disk image: $dmg"
