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
cp assets/cacert.pem assets/icon.bmp assets/icon_f.bmp "$APP/"
{
    cat LICENSE
    printf '\n\nminiz\n\n'; cat src/vendor/miniz-LICENSE.txt
    printf '\n\ncJSON\n\n'; sed -n '2,/^\*\//p' src/vendor/cJSON.c | sed '$d'
} > "$APP/LICENSE"
chmod 755 "$TREE/applications/AudioPocketShelf.app" "$APP/$NAME"*

# The library of the reader lists every document on the storage as a new book,
# so nothing here may look like one.
books=$(find "$TREE" -type f | grep -iE '\.(txt|rtf|docx?|html?|xhtml|pdf|epub|fb2|zip|mobi|prc|azw[0-9]?|kfx|chm|djvu?|tcr|cb[rz7t]|acsm|m4[ab]|mp3|ogg)$' || true)
if [ -n "$books" ]; then
    echo "the reader would show these as books:" >&2
    echo "$books" >&2
    exit 1
fi

(cd "$TREE" && zip -qrX "../$NAME.zip" applications)
echo "release/$NAME.zip"
