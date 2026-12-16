#!/bin/sh
# Builds out/CompanionSurface_Control.bundle (x86_64 + arm64) on a Mac with the Command Line Tools
# and the Qt 6.2.4 SDK (aqt install-qt mac desktop 6.2.4 clang_64 --archives qtbase -O ~/Qt).
# It links to the Qt eMotion LV1 ships (/Library/Application Support/Waves/WavesQtLibs_6.2.4), so
# the driver uses eMotion's own Qt, and is signed ad hoc like Waves' own driver bundles.
#   ./build_mac.sh            build
#   ./build_mac.sh install    build, then copy it into eMotion's Modules folder (eMotion closed)
#   ./build_mac.sh pkg        build, then out/CompanionSurface-Setup.pkg (unsigned installer)
set -e
cd "$(dirname "$0")"
QT="${QT:-$HOME/Qt/6.2.4/macos}"
WQT="/Library/Application Support/Waves/WavesQtLibs_6.2.4/lib"
MODULES="/Applications/Waves/eMotion LV1/Modules"
VERSION=$(sed -n 's/^#define CS_VERSION "\(.*\)"/\1/p' companion_surface.c)
FLAGS="-arch x86_64 -arch arm64 -mmacosx-version-min=11.0 -O2 -fvisibility=hidden"
QTFLAGS="-F$QT/lib -DQT_NO_DEBUG -DNDEBUG"
OUT=out/CompanionSurface_Control.bundle

rm -rf "$OUT" out/obj
mkdir -p out/obj "$OUT/Contents/MacOS"
clang $FLAGS -Wall -c companion_surface.c -o out/obj/companion_surface.o
clang++ $FLAGS -std=c++17 $QTFLAGS -c companion_surface_qt.cpp -o out/obj/companion_surface_qt.o
clang++ $FLAGS -std=c++17 $QTFLAGS -c companion_surface_mac.mm -o out/obj/companion_surface_mac.o
clang++ $FLAGS -std=c++17 -Wall -c companion_surface_macmodes.cpp -o out/obj/companion_surface_macmodes.o
clang++ $FLAGS -bundle -headerpad_max_install_names -o "$OUT/Contents/MacOS/CompanionSurface_Control" out/obj/*.o \
	-F"$QT/lib" -framework QtCore -framework QtGui -framework QtWidgets -framework QtNetwork \
	-framework AppKit -framework CoreGraphics -framework QuartzCore
for fw in QtCore QtGui QtWidgets QtNetwork; do
	install_name_tool -change "@rpath/$fw.framework/Versions/A/$fw" "$WQT/$fw.framework/Versions/Current/$fw" \
		"$OUT/Contents/MacOS/CompanionSurface_Control"
done
sed "s/@VERSION@/$VERSION/" mac/Info.plist > "$OUT/Contents/Info.plist"
codesign --force --sign - "$OUT"
echo "built $OUT $VERSION"
otool -L "$OUT/Contents/MacOS/CompanionSurface_Control" | grep -i qt

if [ "$1" = "pkg" ]; then
	# The payload is only our own folder (/Library/Application Support/Companion Surface), so the
	# Installer never touches the permissions of Waves' folders; mac/postinstall copies the bundle into
	# eMotion's Modules folder and makes /Users/Shared/Companion Surface. Not relocatable: Installer
	# would otherwise update a copy of the bundle found elsewhere (out/).
	ROOT=out/pkgroot
	rm -rf "$ROOT" out/pkgscripts
	mkdir -p "$ROOT" out/pkgscripts
	cp -R "$OUT" "$ROOT/"
	cp mac/postinstall out/pkgscripts/postinstall
	chmod 755 out/pkgscripts/postinstall
	pkgbuild --analyze --root "$ROOT" out/component.plist >/dev/null
	plutil -replace 0.BundleIsRelocatable -bool NO out/component.plist
	pkgbuild --root "$ROOT" --component-plist out/component.plist --scripts out/pkgscripts \
		--identifier com.companionsurface.driver --version "$VERSION" \
		--install-location "/Library/Application Support/Companion Surface" out/CompanionSurface-Setup.pkg
	echo "built out/CompanionSurface-Setup.pkg $VERSION"
fi

if [ "$1" = "install" ]; then
	if pgrep -x "eMotion LV1" >/dev/null; then
		echo "close eMotion LV1 first"
		exit 1
	fi
	rm -rf "$MODULES/CompanionSurface_Control.bundle"
	cp -R "$OUT" "$MODULES/"
	echo "installed in $MODULES"
fi
