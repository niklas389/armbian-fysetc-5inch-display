#!/bin/sh
# Build a signed APT repository from a directory of .deb files.
#
#   tools/make-apt-repo.sh DEB_DIR OUT_DIR BASE_URL
#
# OUT_DIR is replaced and can be served as static files at BASE_URL.
# Signs with the first secret key in the GnuPG keyring, or with the key named
# in APT_SIGNING_KEY_ID. Needs apt-ftparchive (apt-utils) and gpg.
set -eu

[ $# -eq 3 ] || { echo "usage: $0 DEB_DIR OUT_DIR BASE_URL" >&2; exit 2; }
debs=$1
out=$2
url=${3%/}

name=fysetc-5inch-dsi
suite=stable
comp=main
arch=arm64

home=$(sed -n 's/^Homepage: //p' "$(dirname "$0")/../debian/control")

set -- "$debs"/*.deb
[ -e "$1" ] || { echo "no .deb files in $debs" >&2; exit 1; }

key=${APT_SIGNING_KEY_ID:-$(gpg --batch --list-secret-keys --with-colons |
	awk -F: '$1 == "fpr" { print $10; exit }')}
[ -n "$key" ] || { echo "no secret key in the GnuPG keyring" >&2; exit 1; }

rm -rf "$out"
mkdir -p "$out/pool/$comp" "$out/dists/$suite/$comp/binary-$arch"
cp "$@" "$out/pool/$comp/"
cd "$out"

apt-ftparchive --arch "$arch" packages "pool/$comp" \
	> "dists/$suite/$comp/binary-$arch/Packages"
gzip -9nk "dists/$suite/$comp/binary-$arch/Packages"

# Written outside dists/ first, so Release does not list itself.
apt-ftparchive \
	-o "APT::FTPArchive::Release::Origin=$name" \
	-o "APT::FTPArchive::Release::Label=$name" \
	-o "APT::FTPArchive::Release::Suite=$suite" \
	-o "APT::FTPArchive::Release::Codename=$suite" \
	-o "APT::FTPArchive::Release::Architectures=$arch" \
	-o "APT::FTPArchive::Release::Components=$comp" \
	-o "APT::FTPArchive::Release::Description=Fysetc 5-inch DSI touchscreen support for BTT Pi2 / CB2" \
	release "dists/$suite" > Release.tmp
mv Release.tmp "dists/$suite/Release"

gpg --batch --yes --local-user "$key" --digest-algo SHA512 \
	--clearsign -o "dists/$suite/InRelease" "dists/$suite/Release"
gpg --batch --yes --local-user "$key" --digest-algo SHA512 \
	--armor --detach-sign -o "dists/$suite/Release.gpg" "dists/$suite/Release"
gpg --batch --armor --export "$key" > "$name.asc"

cat > "$name.sources" <<SOURCES
Types: deb
URIs: $url
Suites: $suite
Components: $comp
Architectures: $arch
Signed-By: /usr/share/keyrings/$name.asc
SOURCES

fpr=$(echo "$key" | sed 's/..../& /g; s/ $//')
versions=$(awk '$1 == "Version:" { print $2 }' \
	"dists/$suite/$comp/binary-$arch/Packages" | sort -rV | tr '\n' ' ')

cat > index.html <<HTML
<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>$name APT repository</title>
<style>
body { font: 16px/1.5 system-ui, sans-serif; max-width: 46rem; margin: 2rem auto; padding: 0 1rem; }
pre { background: #8881; padding: .8rem; overflow-x: auto; }
</style>
<h1>$name APT repository</h1>
<p>Display and touch support for the Fysetc 5" DSI touchscreen on the
BigTreeTech Pi2 / CB2 with Armbian (arm64).</p>
<pre>sudo curl -fsSLo /usr/share/keyrings/$name.asc $url/$name.asc
sudo curl -fsSLo /etc/apt/sources.list.d/$name.sources $url/$name.sources
sudo apt update
sudo apt install $name</pre>
<p>Updates then arrive with <code>sudo apt update &amp;&amp; sudo apt upgrade</code>.</p>
<p>Available versions: $versions</p>
<p>Source and documentation: <a href="$home">$home</a></p>
<p>Signing key fingerprint: <code>$fpr</code></p>
HTML
