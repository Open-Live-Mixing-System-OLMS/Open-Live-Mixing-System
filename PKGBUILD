# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

# Maintainer: Francesco Nano <francesco.nano@openlivemixingsystem.org>
pkgname=olms-core
pkgver=2.0.0
pkgrel=3
pkgdesc="Open Live Mixing System (OLMS) Core v2.0 — deterministic headless systemd mixer engine"
arch=('any')
url="https://github.com/Open-Live-Mixing-System-OLMS/Open-Live-Mixing-System"
license=('GPL-3.0-or-later')
depends=(
    'alsa-utils'
    'ardour'
    'jack2'
    'jack-example-tools'
    'lsp-plugins-lv2'
    'dragonfly-reverb-lv2'
    'systemd'
    'python'
    'usbutils'
    'pciutils'
    'nodejs'
    'open-stage-control'
)
optdepends=(
    'xorg-server: Ardour 9 GUI developer test mode (olms test)'
    'firefox: Local all-in-one browser console (olms local)'
    'chromium: Alternative local all-in-one browser console'
)
backup=('etc/olms/storage.conf' 'etc/olms/webui.conf' 'etc/olms/auth.json')
install=olms.install
source=()
sha256sums=()

package() {
    local repo_root="${startdir}"

    "${repo_root}/config/scripts/install-symlinks.sh" \
        --repo-root "${repo_root}" \
        --destdir "${pkgdir}"

    install -d "${pkgdir}/usr/share/doc/${pkgname}"
    install -m 0644 "${repo_root}/README.md" "${pkgdir}/usr/share/doc/${pkgname}/README.md"
    install -m 0644 "${repo_root}/INSTALL_GUIDE.md" "${pkgdir}/usr/share/doc/${pkgname}/INSTALL_GUIDE.md"
    install -m 0644 "${repo_root}/LICENSE" "${pkgdir}/usr/share/doc/${pkgname}/LICENSE"
}
