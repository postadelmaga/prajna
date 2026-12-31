#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# Refreshes the translations after changing the interface:
#   prajna.pot   extracted from the QML files
#   *.po         merged with it (untranslated texts show in English)
#   ../contents/locale/*/LC_MESSAGES/*.mo   compiled, shipped in the package
# Needs gettext. Run it, translate the empty msgstr in the .po files, run it again.
set -e
cd "$(dirname "$0")/.."
DOMAIN=plasma_applet_io.github.postadelmaga.prajna

xgettext --from-code=UTF-8 --language=JavaScript --sort-by-file --no-wrap \
    -ki18n:1 -ki18np:1,2 -ki18nc:1c,2 --add-location=file \
    --package-name=prajna --msgid-bugs-address=https://github.com/postadelmaga/prajna/issues \
    -o locale/prajna.pot contents/config/*.qml contents/ui/*.qml
# (KDE's %1 is not a JavaScript format: "%1 %" is a fine percentage)
sed -i -e 's/charset=CHARSET/charset=UTF-8/' -e '/^#, javascript-format$/d' locale/prajna.pot

for po in locale/*.po; do
    lang=$(basename "$po" .po)
    msgmerge --quiet --update --backup=none --no-fuzzy-matching --no-wrap "$po" locale/prajna.pot
    msgattrib --no-obsolete --no-wrap -o "$po" "$po"
    mkdir -p "contents/locale/$lang/LC_MESSAGES"
    msgfmt -o "contents/locale/$lang/LC_MESSAGES/$DOMAIN.mo" "$po"
    echo "$lang: $(msgfmt --statistics -o /dev/null "$po" 2>&1)"
done
