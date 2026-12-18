# Maintainer: Methusan105 <methusan105@users.noreply.github.com>
pkgname=stream-game-installer
pkgver=5.23.37
pkgrel=1
pkgdesc="Zero-cache game archiver and direct-stream installer"
arch=('x86_64')
url="https://github.com/Methusan105/archconfig"
license=('MIT')
depends=('curl' 'gtk4')
makedepends=('gcc' 'nlohmann-json' 'pkgconf')
options=('!debug')

source=('pack_game.cpp'
        'stream_install.cpp'
        'ui.hpp'
        'launcher_html.hpp'
        'gui_gtk.cpp'
        'game_installer_launcher'
        'stream-installer.desktop'
        'LICENSE')

sha256sums=('1b115ad89a6f0c215e7110ddf548bbddd27bcc1582c2aedc033f3fc103a6d76b'
            'ef1297c91fba7f1f398fa0a02b9ad109349fbbabc876d06e31cb8efc5446dad8'
            'c397bd50514159a46db193b755207c046d87a0d1678eccfae5d63098c12a5ca7'
            '2a3d15b4f731825207270bab7eed230eb2e47f570bb7e7380dcc30909d387112'
            'aa864fbf5b6a33dba0d66891cba04748dccc0b1a919cef024227bc0cb07e352a'
            '2247a4ab739b0cc39d2891a68e0e7a75807218f427f85cf06e53b81a50d52478'
            '7c1da4b2fa68065b2602987f94c6ddf742a81b56f47456d9bf6368228ff90d41'
            '31352c710ce288f48e18e5ab221bf44cc3ce59c8cd349eb61a57fce70ff563fc')

build() {
  g++ -std=c++17 -O3 -flto -DNDEBUG -Wall -Wextra ${CPPFLAGS:-} \
    pack_game.cpp -o pack_game ${LDFLAGS:-}

  g++ -std=c++17 -O3 -flto -DNDEBUG -Wall -Wextra ${CPPFLAGS:-} -DHAVE_GTK4 \
    $(pkg-config --cflags gtk4) \
    stream_install.cpp gui_gtk.cpp -o stream_install ${LDFLAGS:-} \
    $(pkg-config --libs gtk4) -lcurl -pthread
}

check() {
  ./pack_game --version
  ./stream_install --version
}

package() {
  install -Dm755 pack_game "$pkgdir/usr/bin/pack_game"
  install -Dm755 stream_install "$pkgdir/usr/bin/stream_install"
  install -Dm755 game_installer_launcher "$pkgdir/usr/bin/game_installer_launcher"
  install -Dm644 stream-installer.desktop "$pkgdir/usr/share/applications/stream-installer.desktop"
  install -Dm644 LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
}
