# AudioPocketShelf

Audiobookshelf for PocketBook. This is a continuation of
[ABS Client](https://github.com/leelynne/abs-pocketbook) by Lee, who wrote the app; it is
not made by the Audiobookshelf project or by PocketBook. What is different here:

- one package for the older readers and for those with the RK3566 (InkPad One, Verta,
  PocketBook Q),
- everything can be done with the page keys,
- follows the dark mode of the reader (firmware 6.8 and newer),
- updates from inside the app,
- downloaded books work without Wi-Fi and can be deleted, newer progress on the server is
  not overwritten,
- e-books of the library can be downloaded and opened in the reader's own app,
- a library can be browsed by genre, author, series, narrator or tag,
- looks like the reader's own apps and speaks its language: English, Slovak, Czech, German,
  Polish, French, Spanish and Italian.

It is a native [Audiobookshelf](https://www.audiobookshelf.org/) client for PocketBook
e-readers, built with the InkView SDK.

The Verse Pro already plays audiobooks perfectly well. What it can't do is talk to your
server. This app is that missing half: it browses your Audiobookshelf library, downloads
books to the device, hands them to the built-in player, and syncs your listening position
back to the server.

It deliberately does **not** implement playback. The firmware's own audiobook player
handles chapters, bookmarks, Bluetooth and the lock screen far better than a third-party
app could — so books are downloaded where the firmware indexes them, and opened with it.

## Features

- **Sign in once, no key typing.** Enter an admin username and password and the app mints
  its own Audiobookshelf API key over the API, stores that, and forgets the password.
  Pasting a JWT on an e-ink keyboard is not a thing anyone should have to do.
- **Browse your library** — paged book lists with cover art, and a detail view with
  author, narrator, series, length, file count, chapter count and description.
- **Categories**: every library opens by genre, author, series, narrator or tag, and lists
  the books in progress, the last one listened to first.
- **Search** any library.
- **Works with the keys alone** — see [Keys](#keys).
- **Updates itself**: Settings, *Check for updates*. The package is checked against its
  SHA-256, and if the new version does not start, the previous one comes back.
- **Download books** with a progress bar and cancel, resuming interrupted transfers rather
  than starting a 300 MB file over. Sleep is held off while transferring, free space is
  checked first, and a cover is written alongside the audio.
- **E-books too.** A book with an EPUB, PDF, MOBI, AZW3, CBR or CBZ can be downloaded to the
  `Books` folder and read in the reader's own app. The reading position is not synced.
- **Play in the stock audiobook app**, at the right book, with chapters.
- **Progress syncs back to Audiobookshelf** on launch — including listening you did
  entirely outside this app, straight from the native player.
- **Works offline.** Without Wi-Fi the app opens the list of downloaded books, with their
  covers, and they play from there.
- **Does not overwrite newer progress.** If another device is further on, the app asks
  which position to keep. Sending progress can be switched off in Settings.
- **Delete books from the reader**, with the size of each book and the free space shown.
- **See the server's position** for a book, so you can tell where you got to on another
  device.
- **Picks up where you left off.** The firmware closes apps when you press Home; the app
  saves your place and returns to it.

## Keys

| Key | Short press | Hold |
|---|---|---|
| Next | next page, then the next book | mark an item; hold again to use it |
| Previous | previous page or book | one step back |
| Back | one step back | |
| Menu | settings | |

While an item is marked, short presses move the mark. Where there is nothing to page, a
short press marks at once. Going back or touching the screen ends it. Everything works by
touch too.

## Tested devices

| Device | Model | Firmware | Notes |
|---|---|---|---|
| PocketBook Verse Pro | PB634 | 6.10 (`U634.6.10.3425`) | Audio over Bluetooth or USB-C; no speaker |

Version 1.2.0 ran there, but its screen was shifted down and the bottom buttons cut off;
1.2.1 fixes that and has so far only run in a simulator. The RK3566 program has not been on
a real reader yet. Nothing else has been tried. The UI scales off `ScreenWidth()`/`ScreenHeight()` rather
than assuming the Verse Pro's 1072x1448, so other 6.x PocketBooks with audio have a fair chance of working — but that is an
expectation, not a claim. Reports welcome.

## Installing

1. Download `audiopocketshelf.zip` from the [latest release](../../releases/latest).
2. Connect the reader over USB and choose the storage/connect option on its screen.
3. Unpack the zip to the root of the reader, so that `applications` in it joins the
   `applications` folder there.
4. Eject the device. The app appears under **Applications**.

Coming from ABS Client: the first start takes over its sign-in and its list of downloaded
books. Then you can delete `applications/ABSClient.app` and the folder
`applications/ABSClient`; the books are elsewhere and stay.

Or build it yourself — see [Building](#building).

Then open it and sign in: enter your server address (`https://abs.example.com`), an admin
username and password, and optionally the account the key should belong to. Creating API
keys requires an admin account on the server; the credentials are used once and never
stored.

If you would rather not type credentials on the device, `scripts/configure-device.sh`
writes the config file directly over USB:

```bash
./scripts/configure-device.sh https://abs.example.com     # prompts for an API key
```

### Where things go on the device

```
applications/AudioPocketShelf.app                  starts the app
applications/AudioPocketShelf/audiopocketshelf*    the programs for both kinds of readers
applications/AudioPocketShelf/abs_client.cfg       server address and API key
applications/AudioPocketShelf/downloads.tsv        which books are downloaded, and where
applications/AudioPocketShelf/covers/              cover cache (20 MB, oldest evicted)
Audio Books/<Author> - <Title>/                    downloaded audio, where the firmware finds it
```

Verbose logging is off unless a trigger file exists:

```
applications/AudioPocketShelf/LOGTRIGGER       ->   writes abs_client.log
```

## Requirements

- An Audiobookshelf v2.x server.
- An **admin** account, if you want the app to create its own API key. Otherwise supply a
  key through `scripts/configure-device.sh`.
- A PocketBook with audio — see [Tested devices](#tested-devices).

## Building

Requires Docker. The PocketBook toolchain is x86_64 Linux, so on Apple Silicon it runs
under emulation inside a container — nothing is installed on the host.

```bash
pip install ziglang==0.15.2   # compiler for the RK3566 program
./scripts/build.sh        # cross-compile -> release/audiopocketshelf.zip
./scripts/deploy.sh       # copy to a PocketBook mounted over USB
./scripts/release.sh      # the same, verified
```

The first build pulls the toolchain image CI uses (~1.7 GB, once). That keeps local
builds and CI on an identical toolchain. If you would rather hold the SDK locally --
for offline builds, or to modify it -- run `./scripts/setup-sdk.sh` and it will be
preferred automatically.

`release.sh` refuses to produce a binary from a dirty tree or failing tests, and checks
the result before handing it over: correct ARM ABI, expected libraries, SQLite linked
statically, no credentials in URLs, and no embedded key material. The output name never
changes, so a release replaces the file rather than adding another one.

Logic in `src/core/` has no InkView dependency and builds natively, so it can be tested
without the SDK, a container, or the device:

```bash
make test
```

## Layout

```
src/core/     pure C -- API shapes, parsing, progress math, paths. Host-testable.
src/ui/       InkView-dependent -- event loop, screens, drawing, networking, downloads.
src/vendor/   cJSON, miniz, stb_image
assets/       launcher scripts, icon, certificates for updates
rk3566/       build for readers with the RK3566
release/      build output (not committed)
spike/        throwaway hardware probes
tests/        host-side tests for src/core
docs/PLAN.md  architecture, the ABS API surface, and what the device actually does
AGENTS.md     orientation for anyone (or anything) working on this next
```

## Security notes

- **The API key is stored in cleartext** in `abs_client.cfg`. PocketBook has no keystore
  and FAT32 has no permissions, so anyone with the device or its USB storage can read it.
  This is why the app uses a scoped, separately revocable API key rather than your
  password — revoke it in Audiobookshelf if the device is lost.
- **Tokens are never put in URLs**, only in an `Authorization` header, so they do not reach
  this app's log, the server's access log, or any proxy between. The logger redacts
  `token=` regardless.
- **`insecure=1` disables certificate checking** for every request, including the sign-in
  that carries your password. The app shows a warning banner whenever it is set. Only use
  it for a self-signed certificate on a server you control.
- **Updates** come from this repository's releases on GitHub, with certificates always
  checked. Your key and server address are not sent there.
- Everything the server sends is treated as untrusted: filenames, ids, titles and image
  data are sanitized before they reach a filesystem path or an on-disk record.

## Known limitations

- **Home exits the app.** It is bound globally in firmware (`gkey.26.0=@KA_mmnu`) and
  never reaches applications, so it cannot be intercepted. The app saves your place and
  restores it; use the on-screen `<` to navigate back within the app.
- **Progress syncs one way**, device to server. Reading the position from another device
  is shown on the book screen, but is not applied automatically — that would mean writing
  to the firmware's own database.
- **No cover art in the stock audiobook list.** The firmware does not appear to render it
  for audiobooks; a `cover.jpg` is written alongside the audio regardless.
- Podcast libraries are filtered out.

## License

MIT — see [LICENSE](LICENSE).

Vendored third-party code keeps its own terms: [cJSON](https://github.com/DaveGamble/cJSON)
(MIT), [miniz](https://github.com/richgel999/miniz) (MIT) and
[stb_image](https://github.com/nothings/stb) (public domain / MIT), all under
`src/vendor/`.

## References

* Audiobookshelf — https://github.com/advplyr/audiobookshelf
* PocketBook SDK — https://github.com/pocketbook/SDK_6.3.0
* PocketBook OPDS client, the structural model for this app —
  https://github.com/j2robin/Pocketbook-OPDSClient
