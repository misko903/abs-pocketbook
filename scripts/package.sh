#!/bin/sh
# Pack both programs into release/audiopocketshelf.zip, one package for every
# reader: unpack it to the root of the reader. The app updates itself from the
# same file, so the names in it must match src/core/update.c.
set -eu
cd "$(dirname "$0")/.."

NAME=audiopocketshelf
TREE=release/package
APP="$TREE/applications/AudioPocketShelf"

rm -rf "$TREE" "release/$NAME.zip"
mkdir -p "$APP"
cp assets/launcher.sh "$TREE/applications/AudioPocketShelf.app"
cp assets/choose.sh "$APP/$NAME"
cp "build/$NAME-allwinner" "build/$NAME-rk3566" "$APP/"
cp assets/cacert.pem assets/icon.bmp assets/icon_f.bmp LICENSE README.md "$APP/"
cp src/vendor/miniz-LICENSE.txt "$APP/miniz-LICENSE"
# The reader can take files with these endings for books.
BOOKS=$(find "$TREE" -type f | grep -iE '\.(txt|html?|tar|zip|lua|rtf|docx?|pdf|epub|fb2|mobi|prc|chm|djvu?|cb[rz])$' || true)
if [ -n "$BOOKS" ]; then
    echo "The reader could show these as books: $BOOKS" >&2
    exit 1
fi
chmod 755 "$TREE/applications/AudioPocketShelf.app" "$APP/$NAME"*
(cd "$TREE" && zip -qrX "../$NAME.zip" applications)
echo "release/$NAME.zip"
