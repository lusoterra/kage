#!/usr/bin/env bash
#
# Build the kage Ark plugin.
#
# Ark does not install its plugin headers, so this script detects the
# installed Ark version, caches the matching upstream source archive under
# ~/.cache/kage, and points CMake at its kerfuffle/ directory.  Nothing is
# vendored into this repository.
#
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
build_dir="${BUILD_DIR:-${root}/build}"
prefix="${PREFIX:-/usr}"
build_type="${BUILD_TYPE:-RelWithDebInfo}"
do_install=0
do_clean=0

for arg in "$@"; do
    case "$arg" in
        --install) do_install=1 ;;
        --clean) do_clean=1 ;;
        --help|-h)
            cat <<EOF
Usage: $0 [--install] [--clean]

Environment:
  ARK_VERSION            Override the detected Ark version
  ARK_BIN                Path to the ark binary (default: ark in PATH)
  KAGE_ARK_SOURCE_DIR    Use an existing Ark source tree instead of downloading
  BUILD_DIR              Build directory (default: ./build)
  BUILD_TYPE             CMake build type (default: RelWithDebInfo)
  PREFIX                 Install prefix for --install (default: /usr)
EOF
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

# Running the whole script through sudo would otherwise download into
# /root/.cache and leave a root-owned ./build next to the sources.  Remember
# the account that invoked sudo so the cache and the build directory stay
# owned by that user.
keep_owner=0
run_uid="$(id -u)"
run_gid="$(id -g)"
cache_home="${XDG_CACHE_HOME:-$HOME/.cache}"
if [[ "$run_uid" -eq 0 && -n "${SUDO_USER:-}" && "${SUDO_USER}" != root ]]; then
    keep_owner=1
    run_user="$SUDO_USER"
    run_uid="${SUDO_UID:-$(id -u "$run_user")}"
    run_gid="${SUDO_GID:-$(id -g "$run_user")}"
    user_home="$(getent passwd "$run_user" 2>/dev/null | cut -d: -f6)"
    if [[ -z "$user_home" ]]; then
        user_home="$(eval echo "~$run_user")"
    fi
    if [[ "${XDG_CACHE_HOME:-}" == /* && "${XDG_CACHE_HOME}" != /root/* ]]; then
        cache_home="$XDG_CACHE_HOME"
    else
        cache_home="${user_home}/.cache"
    fi
fi
cache_root="${cache_home}/kage"

# Give paths created by a sudo run back to the invoking user.
restore_owner() {
    local path="$1"
    if [[ "$keep_owner" -eq 0 || ! -e "$path" ]]; then
        return 0
    fi
    if [[ "$(stat -c %u:%g -- "$path" 2>/dev/null)" == "$run_uid:$run_gid" ]]; then
        return 0
    fi
    chown -R -- "$run_uid:$run_gid" "$path"
}

if [[ "$do_clean" -eq 1 ]]; then
    rm -rf -- "$build_dir"
fi

if [[ -n "${KAGE_ARK_SOURCE_DIR:-}" ]]; then
    ark_source="$KAGE_ARK_SOURCE_DIR"
else
    ark_bin="${ARK_BIN:-}"
    if [[ -z "$ark_bin" ]]; then
        ark_bin="$(command -v ark || true)"
    fi
    if [[ -z "$ark_bin" ]]; then
        echo "error: ark was not found in PATH. Install Ark first." >&2
        exit 1
    fi

    ark_version="${ARK_VERSION:-}"
    if [[ -z "$ark_version" ]]; then
        ark_version="$("$ark_bin" --version | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -n 1)"
    fi
    if [[ -z "$ark_version" ]]; then
        echo "error: could not detect the Ark version. Set ARK_VERSION=x.y.z." >&2
        exit 1
    fi

    ark_source="${cache_root}/ark-${ark_version}"

    if [[ ! -f "${ark_source}/kerfuffle/archiveinterface.h" ]]; then
        mkdir -p "$cache_root"

        archive="${cache_root}/ark-${ark_version}.tar.xz"
        url="https://download.kde.org/stable/release-service/${ark_version}/src/ark-${ark_version}.tar.xz"
        fallback_url="https://invent.kde.org/utilities/ark/-/archive/v${ark_version}/ark-v${ark_version}.tar.gz"

        download() {
            local source_url="$1"
            local destination="$2"
            if command -v curl >/dev/null 2>&1; then
                curl -fL --retry 3 --connect-timeout 20 -o "$destination" "$source_url"
            elif command -v wget >/dev/null 2>&1; then
                wget -O "$destination" "$source_url"
            else
                echo "error: neither curl nor wget is available." >&2
                return 1
            fi
        }

        echo "Downloading Ark ${ark_version} headers (one time, cached in ${ark_source})"
        if ! download "$url" "$archive"; then
            echo "Trying the KDE Invent mirror..."
            archive="${cache_root}/ark-v${ark_version}.tar.gz"
            if ! download "$fallback_url" "$archive"; then
                echo "error: could not download the Ark ${ark_version} source archive." >&2
                rm -f -- "$archive"
                exit 1
            fi
        fi

        tmp="${ark_source}.tmp.$$"
        rm -rf -- "$tmp"
        mkdir -p "$tmp"
        tar -xf "$archive" -C "$tmp" --strip-components=1
        rm -f -- "$archive"

        if [[ ! -f "${tmp}/kerfuffle/archiveinterface.h" ]]; then
            echo "error: the downloaded archive did not contain kerfuffle/archiveinterface.h" >&2
            rm -rf -- "$tmp"
            exit 1
        fi

        rm -rf -- "$ark_source"
        mv "$tmp" "$ark_source"
    fi

    # Everything under the cache may have been created as root by sudo.
    restore_owner "$cache_root"
fi

if [[ ! -f "${ark_source}/kerfuffle/archiveinterface.h" ]]; then
    echo "error: no Kerfuffle headers under ${ark_source}/kerfuffle" >&2
    exit 1
fi

jobs="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)"
jobs=$(( jobs / 2 ))
if [[ "$jobs" -lt 1 ]]; then
    jobs=1
fi

generator=()
if command -v ninja >/dev/null 2>&1; then
    generator=(-G Ninja)
fi

echo "Using Ark headers: ${ark_source}"
cmake -S "$root" -B "$build_dir" "${generator[@]}" \
    -DCMAKE_BUILD_TYPE="$build_type" \
    -DKAGE_ARK_SOURCE_DIR="$ark_source"

echo "Building with ${jobs} job(s)"
cmake --build "$build_dir" --parallel "$jobs" 2>&1 | tee "${build_dir}/build.log"

# A sudo run builds as root; hand the tree back so a later plain ./build.sh
# can update it without permission errors.
restore_owner "$build_dir"

if [[ "$do_install" -eq 1 ]]; then
    echo "Installing to ${prefix}"
    if [[ "$(id -u)" -eq 0 ]]; then
        cmake --install "$build_dir" --prefix "$prefix"
    else
        sudo cmake --install "$build_dir" --prefix "$prefix"
    fi

    if command -v update-mime-database >/dev/null 2>&1; then
        if [[ "$(id -u)" -eq 0 ]]; then
            update-mime-database "${prefix}/share/mime"
        else
            sudo update-mime-database "${prefix}/share/mime"
        fi
    fi
    echo "Restart Ark, then open a .age file."
else
    echo
    echo "Built ${build_dir}/kerfuffle_age.so"
    echo "To install it system-wide:"
    echo "  sudo cmake --install ${build_dir} --prefix ${prefix}"
    echo "  sudo update-mime-database ${prefix}/share/mime"
fi
