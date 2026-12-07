# Spotify signs its own package repository; makepkg verifies the sources with
# this key. Imported into the builder's keyring before makepkg runs.
curl -sS https://download.spotify.com/debian/pubkey_5384CE82BA52C83A.gpg | gpg --import -
