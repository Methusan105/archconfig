#!/bin/sh
# Builds github-release-download-uploader. The web UI is embedded in the binary, so
# ui.html is converted into ui_html.h before compiling.
set -eu
cd "$(dirname "$0")"

python3 - <<'PY'
html = open('ui.html', encoding='utf-8').read()
assert ')UIHTML' not in html
with open('ui_html.h', 'w', encoding='utf-8') as out:
    out.write('// Generated from ui.html by build.sh. Do not edit.\n')
    out.write('static const char* kUiHtml = R"UIHTML(')
    out.write(html)
    out.write(')UIHTML";\n')
PY

g++ -O2 -std=c++17 -Wall -Wextra \
    $(wx-config --cxxflags) \
    main.cpp -o github-release-download-uploader \
    $(wx-config --libs webview,core,base) \
    -lcurl -pthread

echo "built: $(pwd)/github-release-download-uploader"
