# Building Ketch packages

Packaging files for each distribution:

| Distribution | Files | Meant for |
|---|---|---|
| Debian, Ubuntu | `debian/` (at the top of the repository) | Debian 11+, Ubuntu 22.04+ |
| Fedora | `packaging/fedora/ketch.spec` | current Fedora releases |
| Arch Linux | `packaging/arch/PKGBUILD` | current Arch |
| Slackware | `packaging/slackware/` | Slackware 15.0 |

All of them build the version tagged `v0.1.1` on GitHub, so push that tag
before building anything except the Debian package (see "Making a release").

## Debian and Ubuntu

From a checkout of the tag:

    sudo apt install build-essential debhelper libgtk-3-dev libssh2-1-dev pkg-config
    git checkout v0.1.1
    dpkg-buildpackage -us -uc -b
    sudo apt install ../ketch_0.1.1-1_*.deb

`-us -uc` skips signing, which is only needed for uploads to a repository.

## Fedora

    sudo dnf install rpm-build rpmdevtools gcc make gtk3-devel libssh2-devel desktop-file-utils
    rpmdev-setuptree
    spectool -g -R packaging/fedora/ketch.spec
    rpmbuild -ba packaging/fedora/ketch.spec
    sudo dnf install ~/rpmbuild/RPMS/x86_64/ketch-0.1.1-1.*.rpm

`spectool` downloads the release from GitHub into `~/rpmbuild/SOURCES`. The
source RPM in `~/rpmbuild/SRPMS` is what you would upload to Copr.

## Arch Linux

    cd packaging/arch
    updpkgsums          # puts the release's checksum into the PKGBUILD
    makepkg -si

To publish on the AUR, the AUR repository holds only `PKGBUILD` and a
`.SRCINFO`, made with `makepkg --printsrcinfo > .SRCINFO`.

## Slackware 15.0

As root:

    cd packaging/slackware
    wget https://github.com/gapf2010/ketch/archive/v0.1.1/ketch-0.1.1.tar.gz
    md5sum ketch-0.1.1.tar.gz    # put this in MD5SUM in ketch.info
    ./ketch.SlackBuild
    installpkg /tmp/ketch-0.1.1-*-1_SBo.tgz

GTK 3 and libssh2 come with a full installation, so nothing else is needed.
For SlackBuilds.org, submit the contents of this folder in a folder named
`ketch`, without the source tarball.

## Making a release

1. Change the version in:
   - `debian/changelog` (add an entry, for example with `dch -v 0.1.2-1`)
   - `packaging/fedora/ketch.spec` (`Version`, and a `%changelog` entry)
   - `packaging/arch/PKGBUILD` (`pkgver`, and `pkgrel=1`)
   - `packaging/slackware/ketch.SlackBuild` (`VERSION`)
   - `packaging/slackware/ketch.info` (`VERSION` and `DOWNLOAD`)
2. Commit, then tag and push: `git tag v0.1.2 && git push origin main v0.1.2`
3. Update the checksums: `updpkgsums` for Arch, and `md5sum` for Slackware's
   `MD5SUM`. Debian and Fedora need nothing.

To change only the packaging of the same version, raise the release number
instead: the `-1` in `debian/changelog`, `Release` in the spec, `pkgrel` in the
PKGBUILD, or `BUILD` in the SlackBuild.
