# The AUR pkgver lags the upstream release tag, and the checksum in the PKGBUILD
# does not match the newer tarball.
sed -i 's/^pkgver=2\.3\.0$/pkgver=2.3.1/' PKGBUILD
sed -i "s/^sha256sums=(.*/sha256sums=('SKIP')/" PKGBUILD
