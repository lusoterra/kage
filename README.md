# kage

A read-only Ark plugin for [age](https://age-encryption.org/) encrypted files.

It lets Ark open `*.age` files, ask for a passphrase or an age identity, and
then browse or extract the decrypted payload. The payload may be a tar, zip,
7z, a compressed single file, or a plain file; libarchive detects what is
inside after decryption.

## Building

```sh
./build.sh
```

The script detects the installed Ark version, downloads the matching Ark
source archive once into `~/.cache/kage/ark-<version>`, and uses only its
`kerfuffle/` headers. Nothing is vendored into this repository. If you run the
script through `sudo`, the cache and the build directory are still created for
and owned by the user who invoked `sudo`, not by root. If you already have an
Ark source tree:

```sh
KAGE_ARK_SOURCE_DIR=/path/to/ark ./build.sh
```

Install system-wide and refresh the MIME database:

```sh
sudo ./build.sh --install
```

Or install a build you already made:

```sh
sudo cmake --install build --prefix /usr
sudo update-mime-database /usr/share/mime
```

Restart Ark afterwards. In Ark's plugin settings the plugin is called
"age plugin".

## Runtime requirements

- Ark with `libkerfuffle`
- `age` or `rage` in `PATH` (`KAGE_AGE_BINARY` overrides the choice)
- libarchive

## How it behaves

- The MIME type is `application/x-age`, detected by the age header, not only
  by the file extension. ASCII-armored files are supported too.
- The password prompt appears while opening the file, because age has no
  readable index. Cancelling aborts the open.
- Passphrase-encrypted files use Ark's normal password dialog.
- Key-encrypted files use a dialog where you can paste an age identity or load
  a key file. Without a prompt, `~/.config/age/keys.txt`,
  `~/.config/age/identity`, `~/.config/rage/identity` and the usual
  `~/.ssh/id_ed25519` / `id_rsa` are tried first.
- A wrong passphrase or identity reopens the prompt instead of failing.
- `encrypted.txt.age` is shown as one file named `encrypted.txt`.
- `notes.txt.gz.age` is shown as one decompressed file named `notes.txt`.
- `backup.tar.gz.age` is listed as a real tar and extracted with paths,
  permissions and timestamps.
- 7z, rar, xar, cab and ISO payloads are spooled into an anonymous `memfd`
  because libarchive needs seeking for them. Everything else is streamed
  directly from age. The spooled buffer lives in RAM/swap and is capped at
  4 GiB by default; set `KAGE_MAX_PLAINTEXT_MB` to change the ceiling (0
  removes the limit).

## Security notes

- The passphrase or identity is kept only in memory and zeroed when the
  archive is closed or a new attempt is made. It is never written to disk,
  settings, KWallet or a command line.
- Kerfuffle's own password field only receives a non-secret sentinel, so the
  real secret is not left in Ark's `QString`.
- The decrypted payload is not cached between operations. Listing and
  extraction each decrypt the stream again, like Ark's encrypted zip support.
  The only exception is the `memfd` used transiently for seek-requiring
  formats; it is closed when the operation ends.
- The age stream is drained to the end, so age's final integrity check is
  verified before a successful result is reported.
- Ark's own Preview/Open action extracts the selected file to Ark's temporary
  directory on disk. That is Ark behavior, not this plugin.

## Not implemented

- Creating or modifying `.age` files. The plugin is read-only.
- Nested archive passwords (for example a password-protected zip inside age).
- Passphrase-protected identity files that require a second prompt.

## How the Ark headers are found

Ark does not install its plugin headers. The build script (or CMake's
`FetchContent` fallback) fetches the Ark source archive tagged with the
installed `ark --version` and points the compiler at its `kerfuffle/`
directory. The plugin ABI is tied to `libkerfuffle.so.<major>`, so rebuild
after a major Ark upgrade.
