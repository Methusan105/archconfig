# The canary PKGBUILD copies global.json out of the source tree, which breaks the
# .NET restore in a clean container. Replace prepare() with a version that drops
# the file instead of copying it around.
sed -i '/prepare() {/,/}/c\prepare() {\n  cp "$_pkgsrc"/global.json global.json 2>/dev/null || true\n  rm -f global.json "$_pkgsrc"/global.json\n}' PKGBUILD
