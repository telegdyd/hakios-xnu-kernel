# sapd: the App Store's signature, made on the phone

Some requests of Apple's media services carry an `X-Apple-ActionSignature` header: the App Store's
storefront token and its amp-api catalog pages (Today among them), Weather's forecasts, and the token
WeatherKit asks for to show the weather badge in Maps. AppleMediaServices (AMS) makes that header with
FairPlay SAP, which Apple calls Mescal. On this phone that path cannot work: Apple's own CoreFP fails
(`-42184`, `SAPInit` `-42605`) and `fairplayd` does not serve. Without the header Apple sends back
nothing useful, so the App Store stays empty and Weather shows no data.

`sapd` makes the signature instead. It is a small HTTP service around the SAP engine of
[ipatool](https://github.com/majd/ipatool) v2.8.1. The engine runs the x86-64 CoreFP from a macOS
update in the [Unicorn](https://www.unicorn-engine.org/) emulator, which translates it to arm64 while
it runs. It does SAP's setup handshake with Apple once, and from then on signs whatever it is given.
The signature comes from Apple's software, not from a Secure Enclave, so this phone can make one that
Apple accepts. Signing does not sign anybody in: the catalog is browsed without an Apple ID.

```
App Store, Weather, store daemons (AMS)
  |  libhakios-mescal.dylib (components/apple-id/src/inject_mescal.m) replaces AMS's Mescal signing
  v
POST http://127.0.0.1:8099/sign      body: the bytes AMS wants signed
  v
sapd, on the phone                    once: certificate from s.mzstatic.com, setup at fpinit.itunes.apple.com
  |
  v  the signature, which AMS puts into X-Apple-ActionSignature; the request then goes to Apple as usual
```

The library replaces `-[AMSMescalSession signData:bag:error:]`, `+[AMSMescal
signaturePromiseFromData:type:bag:]` and `-[AMSMescalFairPlay signData:error:]`. When sapd does not
answer, each of them falls back to the phone's own path, which fails as it did before. sapd listens on
the loopback address only and is not meant to be reached from another machine.

## Where it comes from

There is no ready-made sapd to download, and none should be published: what the build produces
contains Apple's code (CoreFP and the frameworks around it, from macOS). You build it yourself from
four pinned sources:

| Piece | Where it comes from | Pinned by |
| --- | --- | --- |
| The service, `main.go` | This directory | The repository |
| The SAP engine | The Go module `github.com/majd/ipatool/v2@v2.8.1`: its `internal/sap` package and its Unicorn patch for iOS, `unicorn-ios.patch` | The version, through Go's checksum database |
| Unicorn 2.1.4 | The release archive on GitHub (`UNICORN_TARBALL` for a copy you already have) | Its SHA-256 in `build-ios.sh` |
| `CoreFP`, `CoreFP.icxs`, `fairplayd`, `FairPlayIOKit`, `AppleMediaServices`, `commerce`, `adid` | Apple's macOS 27 (26A434) files, fetched by ipatool, which reads only what it needs | ipatool's own checks |

Go lets only the ipatool module itself import `internal/sap`, so the build copies the module into a
temporary directory and adds the service to it as `cmd/sapd`. Nothing from ipatool is kept in this
repository.

## What the build needs

On Linux:
- Go 1.25 or newer (ipatool's `go.mod`);
- `clang`, `clang++`, `llvm-ar`, `llvm-ranlib` and `llvm-install-name-tool` in `/usr/bin` (the script
  calls them by that path);
- CMake, Ninja, curl, patch and `ldid`;
- the iPhoneOS 16.5 SDK and cctools `ld64`, both from [theos](https://theos.dev) on Linux
  (`$THEOS/sdks/iPhoneOS16.5.sdk`, `$THEOS/toolchain/linux/iphone/bin/ld`). `darwin/userland/env.sh`
  uses the same two;
- network access the first time, for the Go module, Unicorn and Apple's package.

## Build

From the repository root:

```sh
export SDK="$THEOS/sdks/iPhoneOS16.5.sdk"
export LD64="$THEOS/toolchain/linux/iphone/bin/ld"
export SAPD_DIR="$HOME/hakios-build/sapd"     # a directory that does not exist yet
tools/sapd/build-ios.sh "$SAPD_DIR"
file "$SAPD_DIR/sapd-ios"                     # Mach-O 64-bit arm64 executable
```

`build-ios.sh` does the following:
1. downloads ipatool v2.8.1 through the Go module proxy, copies it to a temporary directory and adds
   `main.go` to it as `cmd/sapd`;
2. has ipatool load the four Apple files into
   `${XDG_CACHE_HOME:-$HOME/.cache}/ipatool/sap/apple-assets-macos-27-26A434-arm64-v5`. Files already there are checked,
   missing or bad ones are fetched again;
3. downloads Unicorn 2.1.4, checks its SHA-256 and applies ipatool's iOS patch. Under the patch the
   emulator's code buffer is switched between writable and executable instead of using `MAP_JIT`. The
   script then builds Unicorn as a static arm64 library for the x86 target;
4. builds sapd for `ios/arm64` with cgo. Unicorn is linked in whole and its symbols are exported,
   because the engine finds `uc_*` at run time through `dlsym`;
5. signs sapd with `ldid` and `sapd-ent.plist`. `dynamic-codesigning` is for the emulator's generated
   code, `get-task-allow` and `no-container` let it run as a plain program;
6. moves the result into `SAPD_DIR` only if every step succeeded.

`JOBS=N` limits how many compiles run at once (by default, one per CPU). If Go's caches and the Apple
files are already there, a repeat build takes about 15 seconds. The first build spends most of its
time on downloads and on Go's first compile. The result is about 115 MB:

```
$SAPD_DIR/sapd-ios                                                the signer, about 38 MB
$SAPD_DIR/sap-cache/apple-assets-macos-27-26A434-arm64-v5/        Apple's seven files (78 MB)
```

Keep it on your machine. The SDK, Apple's files and the build output do not belong in a repository.

## Into the phone's images

The App Store is part of the system, so sapd is in every image; nothing about it is switched on or off.

**System image.** sapd and its files are too big for the RAM disk: the loader takes the kernel and the RAM
disk in one download of at most 62 MB, and the RAM disk alone nearly fills it. So `mkimage26.py` puts them
in the system image on the flash, from `SAPD_DIR`, and refuses to make a system image without them (only
`--min`, a test image, has none):

```sh
SAPD_DIR="$SAPD_DIR" LAUNCHDAEMONS="$DARWIN_FW/jobs26" WORK="$DARWIN_FW/image-tree" \
    python3 darwin/tools/mkimage26.py --prune --metal "$DARWIN_FW/system27.apfs"
```

Its output includes `mkimage26: sapd and its SAP asset files at /usr/local/sapd`. On the phone this
gives `/usr/local/sapd` and Apple's files in
`/usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-macos-27-26A434-arm64-v5/`, all read-only,
which is all sapd needs. sapd's state, the Apple ID session (`/private/var/local/sapd/ipatool-keyring`), is
the user's: sapd makes it on the data volume, and it is never in an image or a repository.

**RAM disk.** `darwin/userland/root26-darwin.sh` adds the boot job `/usr/local/sapd >> /var/sapd.log &`, and
the libraries:
- the store library (`components/apple-id/src/inject_store.c`) in `appstored`, `amsaccountsd`, `AppStore`,
  `accountsd` and `jetpackassetd` (which fetches the packs that draw Today);
- the signing library (`inject_mescal.m`) in every process that signs with AMS Mescal: the App Store and its
  daemons, the media apps, Weather and WeatherKit's token service. It hooks only the processes that have the
  AMS Mescal classes and does nothing in the others;
- a stand-in for `fairplayd.H2`, so that FairPlay calls fail fast instead of hanging;
- for Apple ID sign-in, the keychain library (`inject_kc.c`) and the anisette library (`inject_anisette.m`).

It also writes the store library's settings to `/var/hakios-store.conf` (below). The boot job runner is not a
shell and always sets `HOME=/var/mobile`. sapd therefore sets its own `HOME` to `sapd-home`, next to its own
file, so it can find its asset files.

`STORE_FROM_VAR=1`, a diagnostic for RAM runs, puts the store library in `/var/hakios` instead of `/hakios/lib`,
so you can replace it over SSH between two launches of the App Store. The code is the same either way.

### Media & Purchases sign-in

The store answers `auth/v1/native` from a device it does not know with `X-Apple-AMD-Action: SP` and a challenge. AMS
then provisions the store's own anisette and sends the request again with an `X-Apple-AMD` proof. `adid` cannot finish
that on this phone, so `libhakios-anisette` gives the step to sapd:

| Request | What it does |
| --- | --- |
| `POST /amd-provision` (the challenge, base64) | Provisions at `auth/v1/otp/1.5/finish` and keeps the state in the keyring as `anisette-v4`. `204` when done. |
| `POST /amd-erase` | Forgets that state, for the store's `RP` action. |
| `GET /amd?url=URL` | The `X-Apple-AMD` and `X-Apple-AMD-M` headers for a request, made from that state. |
| `GET /guid` | The device the proofs are made for. The store's requests carry the same `guid`. |

### App Store catalog

The store library's settings, which the image writes to `/var/hakios-store.conf`:

| Switch | Why it is needed |
| --- | --- |
| `HAKIOS_MAKE_TYPES=1` | accountsd builds its default content: 55 account types, the iTunes Store among them. This phone has never had them, and without them AMS has no account and no client is allowed one. |
| `HAKIOS_FAKE_MEDIA_TOKEN=1` | Today asks for a media token before it builds any request. With no Apple ID and no Secure Enclave that request fails, and the page is never asked for. The library answers with a token it makes up, and the request goes out. |
| `HAKIOS_NO_APPSSO=1` | CFNetwork's AppSSO check fails here (`-1000`), and jetpackassetd then never fetches the Today packs. The library tells every request in the processes it is loaded into to skip that check. |
| `HAKIOS_FIX_ICONS=1` | amp-api sometimes answers with a placeholder `iconArtwork` next to a real `artwork`. The library points the placeholder at the real picture, so the lists show icons. |
| `HAKIOS_TOKEN_REUSE=0` | Not in the image's settings: on unless set to 0. A workaround, since the native path needs a Private Access Token, which needs a Secure Enclave. Without one, AMS asks for a new media token for every search and retry. The library hands out the saved token while Apple's own check says it is good (300 s). |
| `HAKIOS_HOST=ADDRESS` | Not in the image's settings. It names a computer running debugging helpers, which are not in this repository: a log sink on port 8100, a proxy on 8101 (with `HAKIOS_PROXY_HOSTS=1`) and an SNI pipe on 8443. If it is not set, all three are off and every request goes straight out. sapd never uses it. |

Each process reads `/var/hakios-store.conf` only once. After you change the file, kill the processes
that use it. launchd starts the daemons again with the new settings, and the App Store reads them the
next time you open it.

## Check it on the phone

`/var/sapd.log`:

```
sapd: listening on 127.0.0.1:8099        right after boot
sapd: signer ready                       once Wi-Fi is up and the setup handshake has finished
sign(47 bytes) -> signature 485 bytes    one line per signature asked for
```

Before Wi-Fi connects, sapd may log `warning: initial signer setup failed (will retry on first
request)`. This is normal: the first `/sign` request sets the signer up again. In the boot log, the
signing library adds lines like `hakios: mescal: … -> sapd … bytes`. The App Store then opens on Today
with its stories, and Weather shows the forecast.

## When it does not work

| What you see | What to check |
| --- | --- |
| There is no `/var/sapd.log` | Whether `/usr/local/sapd` is there: a system image from before sapd was built in has none, and the boot job then fails without a message. |
| `listening`, but no `signer ready`, and `sign(…) failed` lines | Whether the phone can reach `s.mzstatic.com` and `fpinit.itunes.apple.com`, and whether Apple's files are in `/usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-macos-27-26A434-arm64-v5/`. |
| `hakios: mescal: … sapd gave nothing, falling back` | sapd is not running or does not answer on `127.0.0.1:8099`. |
| Signatures are made, but the App Store stays on Loading or Today is empty | The contents of `/var/hakios-store.conf` on the phone, against the settings above. |
| Apple answers 429 after many App Store restarts in a row | Apple's rate limit. Wait about 15 minutes. |
