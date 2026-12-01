#!/usr/bin/env bash
# Validate the installable artifact, including resources and runtime dependencies.
set -euo pipefail
package=${1:?Usage: verify-package.sh path/to/cutefish-compositor.deb}
[[ $(dpkg-deb -f "$package" Package) == cutefish-compositor ]]
dpkg --compare-versions "$(dpkg-deb -f "$package" Version)" gt 1.0-1
contents=$(dpkg-deb --fsys-tarfile "$package" | tar -tf -)
for resource in \
    usr/bin/cutefish-compositor \
    usr/bin/cutefish-crystal-glass-settings \
    usr/bin/cutefish-screenshot \
    usr/share/applications/org.cutefish.CrystalGlass.Settings.desktop \
    usr/share/dbus-1/interfaces/org.cutefish.CrystalGlass.xml \
    usr/share/icons/hicolor/scalable/apps/crystal-glass.svg; do
    grep -Fx "./${resource}" <<< "$contents" > /dev/null
done
dependencies=$(dpkg-deb -f "$package" Depends)
[[ -n "$dependencies" && "$dependencies" == *cutefish-toolkit* && "$dependencies" == *libpipewire* ]]
if grep -E '(^|, )[a-z0-9.+-]+-dev([ ,(]|$)' <<< "$dependencies"; then
    echo 'Unexpected development dependency in runtime package' >&2
    exit 1
fi
dpkg-deb --info "$package"
printf 'Package resources, version and runtime dependencies: OK\n'
