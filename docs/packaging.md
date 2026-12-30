# Packaging

One installer, `Revenant-Setup.exe`, built by Forge. It carries both programs.

Everything below was measured on 2026-09-21 on the development machine against
Qt 6.8.3 `msvc2022_64`, Visual Studio 17.14 and the `ci` preset. Where a number
appears, the command that produced it is named, because the Qt tree here is an
aqtinstall checkout with no MaintenanceTool and the version and plugin set are
facts about this machine rather than about Qt.

## The pieces

| | |
| --- | --- |
| `installer.toml` | The Forge config at the repository root. Product identity, install directory, preflights, the desktop shortcut option, the shortcuts and the gateway's hooks |
| `scripts/stage-payload.ps1` | Assembles the payload directory out of the two build trees, licence material included |
| `scripts/generate_notices.py` | Writes each program's third-party notices from the tree that built it |
| `scripts/corresponding_source.py` | Records which copyleft sources went into the engine, then fetches, checks and zips them. Also fetches and checks the Qt and FFmpeg source archives, and fails a payload holding a DLL none of them covers |
| `scripts/client-sources.json` | The Qt and FFmpeg source archives the release page mirrors, each pinned by URL, SHA256 and size, with the payload files it is the source of |
| `licenses/` | The LGPL texts and the SPDX licence texts the notices need, with where each came from in `generate_notices.py` |
| `package` job in `.github/workflows/ci.yml` | Unsigned installer and the corresponding-source archive on every build, as artifacts. Fetches and checks the Qt and FFmpeg archives too, and does not keep them |
| `release` job in the same file | Signed installer, the corresponding-source archive and the Qt and FFmpeg source archives on a `v*` tag, published to the release together |

## Reproducing it locally

Build both trees, stage, forge. Nothing here needs a C++ toolchain past the
two builds: `lwforge` stamps a config and a directory into a copy of a prebuilt
stub.

```powershell
powershell -File .\scripts\build.ps1 -Preset ci -Gpu 0
cd ui; cmake --preset vs; cmake --build --preset vs; cd ..

.\scripts\stage-payload.ps1 -Clean

lwforge.exe build --config installer.toml --payload dist\stage `
  --stub lwstub.exe --out dist\Revenant-Setup.exe --dev
```

`--dev` marks the container an unsigned development build, which the stub
displays. `lwforge` refuses an unsigned stub without it, which is the check
that stops an unsigned uninstaller landing in Program Files where Settings
invokes it elevated.

Get `lwforge.exe` and `lwstub.exe` from the `Locke-Werks/Forge` release rather
than building Forge: the release stub is already signed, which is what makes
the embedded uninstaller signed without a second signing pass here. CI pins
`FORGE_VERSION`. Read the version note in `Forge/docs/using-forge-in-ci.md`
before moving the pin: a pin older than v0.3.0 does not fail the build on
`[[options]]`, it inverts them, and a `when` then fires unconditionally.

The local verification of this config ran against `lwforge` built from the
Forge working tree, not against the pinned release. It produced:

```
Revenant 0.1.0
  payload   135 files, 72861828 bytes raw
  container 25999288 bytes at offset 493568
  output    dist\Revenant-Setup.exe (26492856 bytes)
```

`--check-only` on the result listed the one option and passed all four
preflights.

## What is in the container

135 files, 69.5 MB on disk, 26.5 MB as the finished installer. `lwforge` reports
136 payload members: the extra one is the stub itself, added at
`.lw\uninstall.exe`, which is the embedded uninstaller.

| Part | Files | Size |
| --- | --- | --- |
| `revenant-engine.exe` and `LICENSE.txt` | 2 | 6.2 MB |
| `revenant-ui.exe` and the Qt runtime it needs | 133 | 63.2 MB |
| Notices and licence texts, below | 4 | 0.2 MB |

The last row was added on 2026-09-22 and the counts above it were measured the
day before. The table is kept as the 2026-09-21 measurement; the payload has
grown twice since.

Measured on 2026-09-23 in the release dry run below, from a clean worktree at
`b43d763`: staging each half separately and merging them, the way the
`package` job does, gave **199 files, 80,325,761 bytes**, identical file for
file to one `stage-payload.ps1` run over both. `lwforge` v0.4.0 reported 200
payload members, the stub included, and a 28,634,280 byte installer. The
`package` job on the same commit, run 35944382945, staged 199 files and
80,327,809 bytes. The 60 files over the earlier 139 are `QtQuick.Dialogs` and
`Qt.labs.folderlistmodel` with their four libraries, described under "What
the client actually needs".

WHAT THIS PARAGRAPH USED TO SAY, in its second sentence: "so the payload is
now 139 files. Staging both halves that day wrote 139 and `lwforge inspect`
listed all four licence members in the container." True on 2026-09-22, and
stale from the commit that kept the file dialog's modules.

**Speech to text, 2026-10-03, grew the engine and nothing else.**
`revenant-engine.exe` went from 8.3 MB to 66.3 MB, nearly all of it the
compiled Vulkan shaders ggml embeds in its backend. whisper.cpp and ggml are
static, so no new DLL ships and the payload's file count does not move; the
one new import is `WINHTTP.dll`, which is Windows'. The speech model is not in
the payload: the engine downloads it, 1.6 GB, into
`%LOCALAPPDATA%\Revenant\models` the first time somebody turns speech to text
on, and the installer neither fetches it nor removes it. `docs/clean-room.md`,
"Speech to text, and the first model file", has the pin and the licence
position.

**Since 2026-11-02 the engine half carries `revenant-rtl-serial.exe`, and since
2026-12-25 `revenant-gateway.exe`**, the gateway for paired clients, from
`build/ci/tools/gateway/`. No other file comes with either. `docs/gateway.md`
says what the gateway is.

**The phone web app was in the payload from 2026-11-02 to 2026-12-26**:
`revenant-webgate.exe` and the fifteen files of `web/` that it served. The
extracted payload measured 160.1 MB on 2026-11-02, with the web app and without
`revenant-gateway.exe`, and 161.1 MB in 205 files on 2026-12-26, the other way
round. `installer.toml` sizes its free-space preflight from that. The table
above and the counts under it are earlier and were not redone.

### The licence material

| Member | From | For |
| --- | --- | --- |
| `LICENSE.txt` | `LICENSE`, byte for byte the FSF's GPL-3.0 text | Revenant, both programs |
| `THIRD-PARTY-NOTICES-engine.txt` | `generate_notices.py engine`, over `build/ci/vcpkg_installed/x64-windows-static` | Every port linked into the engine, with its licence verbatim, the LGPL-2.1 section 6 notice for libusb, the GPL note for rtlsdr, and pthreads4w's upstream `NOTICE` |
| `THIRD-PARTY-NOTICES-client.txt` | `generate_notices.py client`, over the client's vcpkg tree, Qt's `sbom/*.spdx.json` and the FFmpeg DLLs themselves | capnproto, Qt 6.8.3 under LGPL-3.0 with the 55 distinct bundled components its SPDX documents attribute in the four modules shipped, FFmpeg as the DLLs report it, the Visual C++ runtime, and an appendix with every licence text those name |
| `licenses/LGPL-2.1.txt` | gnu.org, 2026-09-22 | libusb, FFmpeg |
| `licenses/LGPL-3.0.txt` | gnu.org, 2026-09-22 | Qt |

Two notices files rather than one because the halves are staged by different
CI jobs on different checkouts, and each can only describe the tree it has.

The FFmpeg paragraph is measured, not copied from Qt's documentation. The
generator loads the five DLLs and asks each for its licence, and asks
`avcodec` for its configure line: "LGPL version 2.1 or later" from all five,
version 7.1, configured with `--enable-shared --disable-static` and no
`--enable-gpl`.

The generator fails rather than writing a file with a hole in it: a port with
no `copyright` or no `vcpkg.spdx.json`, a Qt attribution whose SPDX identifier
has no text under `licenses/spdx/`, and pthreads moving off the version its
`NOTICE` was taken from all stop the stage, naming the thing that is missing.

### One directory, not two

The engine is `/MT` and the client is `/MD`, and that split is why they are two
processes: a `std::string` handed across it in-process is allocated on one heap
and freed on another. It is not a reason for two payloads or two directories.

Measured with `dumpbin /dependents` on `revenant-engine.exe`: `WS2_32.dll`,
`bcrypt.dll`, `SHELL32.dll`, `ADVAPI32.dll`, `ole32.dll`, `vulkan-1.dll`,
`KERNEL32.dll`, and since speech to text on 2026-10-03 `WINHTTP.dll`, which
fetches the speech model, all of them Windows' own or the driver's. No
`MSVCP140`, no `VCRUNTIME140`. The engine imports no C
runtime DLL at all, so it cannot resolve the wrong one out of a directory that
also holds the client's. Everything installs into `{ProgramFiles}\Revenant`
side by side, which is also what the client's own DLL resolution wants: Windows
searches the directory of the executable being launched, so the Qt libraries
have to sit beside `revenant-ui.exe`.

WHAT THIS PARAGRAPH USED TO SAY, as the whole list: "`ole32.dll`,
`vulkan-1.dll`, `KERNEL32.dll`. No `MSVCP140`, no `VCRUNTIME140`." The model
download's WinHTTP made it eight imports on 2026-10-03, and no DLL ships for
it.

`vulkan-1.dll` is the loader and arrives with the graphics driver. It is not in
the payload and must not be.

### What the client actually needs, as distinct from what windeployqt copies

`windeployqt` copies what it finds. Measured: its output for this client, minus
PDBs and the test binary, is **1303 files and 114.0 MB**. Launching
`revenant-ui.exe` from that directory with `PATH` reduced to
`C:\Windows\system32;C:\Windows;C:\Windows\System32\Wbem` and the working
directory set elsewhere, the process loaded **38 modules**, all of them from
that directory and none from anywhere but that directory and `C:\Windows`. The
window came up titled `Revenant  ·  waiting for 127.0.0.1:17690`, which is the
client running with no engine, so the run reached the QML, the scene graph and
Qt Multimedia's backend.

The staged payload holds those 38 plus the files that are read rather than
loaded. Repeating the same launch against the staged payload produced the same
38 modules and the same window.

Kept, and why:

- The sixteen `Qt6*.dll` that loaded. `Qt6Network` and `Qt6OpenGL` are not
  linked by `ui/CMakeLists.txt`: Qt Multimedia pulls the first and Qt Quick the
  second. `Qt6Svg` is pulled by the `qsvg` image format plugin.
- `platforms/qwindows.dll`, and the four `imageformats` plugins, which Qt loads
  while building its list of supported formats.
- `multimedia/ffmpegmediaplugin.dll` and five FFmpeg libraries, 18.3 MB
  together. See below.
- Eight Visual C++ redistributable DLLs, of which five loaded. The other three
  are members of the same redistributable, are loaded on demand, and come to
  under 2 MB. Shipping a redistributable minus the parts one execution did not
  touch is how a rare path becomes a loader dialog on somebody else's machine.
- Eight QML modules copied whole, plus the loose files at the root of `QtQuick`
  and `QtQuick/Controls`. A QML module is its `qmldir`, its `.qmltypes`, its
  `.qml` files and its plugin together, and a partial copy fails at import with
  a message naming a type rather than a file.
- `QtQuick.Dialogs` and its libraries, `Qt6QuickDialogs2`,
  `Qt6QuickDialogs2QuickImpl` and `Qt6QuickDialogs2Utils`, since 2026-09-23,
  for the file dialog in the picker's recording section. On Windows the dialog
  is the native one, served by the platform plugin; the module carries a
  drawn fallback under `quickimpl`, which imports `Qt.labs.folderlistmodel`,
  so that module and `Qt6LabsFolderListModel` are kept too rather than the
  fallback failing at import. These four were NOT in the measured run's module
  list: the dialog loads them when it opens, and the offscreen run that
  measured the rest never opens one. They are kept on the import, which
  `scripts/stage-payload.ps1` says beside them.

WHAT THE FIRST ITEM OF THAT PAIR USED TO SAY: "Six QML modules copied whole".
The two added for the file dialog made it eight.

`qtquick2plugin.dll` and `QtQml`'s `qmlplugin.dll` are in the payload and did
not load. Their `qmldir` marks them optional and the linked Qt libraries
register the types, so they are dead weight in this build and 100 KB. They stay
because a module missing a file its `qmldir` names is a failure mode that does
not announce itself at build time.

### The FFmpeg finding, which corrects a comment in the tree

`ui/CMakeLists.txt` used to say that raw PCM through `QAudioSink` is served by
the windows platform backend, that nothing on this path depends on FFmpeg, and
that an install that carries only the windows one still plays audio. It was
written to decide this payload.

Measured, and it is the other way round. `multimedia/ffmpegmediaplugin.dll` is
in the loaded module list together with `avcodec-61`, `avformat-61`,
`avutil-59`, `swresample-5` and `swscale-8`. `windowsmediaplugin.dll` is not
loaded at all. FFmpeg is the default Qt Multimedia backend in Qt 6.8 and the
client sets no override, so the backend that initialises `QMediaDevices` and
serves `QAudioSink` is the FFmpeg one and the five libraries come with it.

That is 18.3 MB of a 63.2 MB client payload. Dropping it means putting
`QT_MEDIA_BACKEND=windows` into the process before Qt Multimedia initialises,
which is a change to `main.cpp` and a claim about the Windows backend that
would then need its own measurement on the audio path. It is not a packaging
decision and it is not made here.

### What was left out, and what each exclusion gives up

| Left out | Size | What it costs |
| --- | --- | --- |
| Six Qt Quick Controls styles and NativeStyle | 6.7 MB | Nothing reachable. `main.cpp` calls `QQuickStyle::setStyle("Basic")`, so a style set through `QT_QUICK_CONTROLS_STYLE` is overridden before the QML loads |
| `opengl32sw.dll` | 19.7 MB | The software OpenGL fallback. Qt Quick's RHI defaults to Direct3D 11 on Windows, which falls back to WARP in software without this file. `QSG_RHI_BACKEND=opengl` on a machine with no OpenGL driver will not start |
| `dxcompiler.dll` and `dxil.dll` | 15.1 MB | `QSG_RHI_BACKEND=d3d12` will not start |
| `qmltooling` | 1.0 MB | The QML debugger and profiler, reachable only with `-qmljsdebugger` on the command line |
| `QtQuick/Effects`, `QtQuick/Shapes` | small | `Main.qml` imports `QtQuick`, `QtQuick.Controls`, `QtQuick.Layouts` and `Revenant`, and neither of these; `RecordingSection.qml` adds `QtQuick.Dialogs`, which is kept, and neither of these either |
| `windowsmediaplugin.dll`, `networkinformation`, `tls`, `iconengines`, `generic/qtuiotouchplugin` | small | Unloaded in the measured run. The TLS backends matter only to `QSslSocket`, which nothing here opens: the RPC wire is plaintext Cap'n Proto over a socket |

Three of those are one-line reversals in `scripts/stage-payload.ps1`. The script
fails the build when a file on its keep-list is missing, so a Qt upgrade that
renames something stops there, where the message names the file, rather than at
first launch on somebody else's machine, where the message names one DLL and
reads as a broken build.

## What the installer does to a machine

Machine scope, `{ProgramFiles}\Revenant`, elevation required. `installer.toml`
carries the reasoning for each of these inline; the summary:

- **Preflights.** Windows 11 by build number, 512 MB free on the install
  volume, and neither `revenant-engine.exe` nor `revenant-ui.exe` running.
  `revenant-gateway.exe` is deliberately not a preflight: it runs in the
  background with no window, so the `pre_install` hook below stops it instead. A
  running engine or client refuses the install with exit 1603 and the person has to close
  it: `restart_manager = true` is set on both and Forge v0.4.0 does nothing
  with it, see the comment in `installer.toml`. The name matches any process
  on the machine, from any path, so an engine running out of a build tree
  blocks an install as well. WHAT THIS ITEM USED TO SAY: "the last two with
  `restart_manager` so an upgrade offers to close them rather than refusing."
  The stub has never offered. There is no Vulkan preflight: the engine imports
  `vulkan-1.dll` and would genuinely fail without it, but the client is a
  remote user interface with every reason to be installed on a machine that
  will never open a GPU.
- **Actions.** An Add/Remove Programs entry and a Start Menu shortcut to the
  client. A desktop shortcut behind the option `desktop_shortcut`, defaulted off
  and answerable unattended with `/O:desktop_shortcut=on`. It is the only option.
- **The gateway has no sign-in option and no shortcut.** The desktop's
  Phones and tablets page starts it and has the switch for starting it at
  sign-in, a per-user `HKCU\...\Run` value, "Revenant gateway", which starts
  off. An HKLM value would contradict the switch. A "Pair a phone" shortcut
  would need arguments, which a Forge shortcut does not have;
  `revenant-ui.exe --pair` opens the pairing window alone. Uninstall clears the
  value for the person who uninstalls. Anyone else who had switched it on keeps
  one naming a program that is gone.
- **Six hooks, all of them `revenant-gateway.exe`.** Hook phases need Forge
  v0.4.0 or later.
  - `--stop` in `pre_install` and `pre_uninstall`, as the installer, `vital`,
    60 s, so no image is held open while files are swapped or removed.
    docs/gateway.md, "Stopping it", has what it does. It also stops every
    running `revenant-webgate.exe` that an earlier version left. `pre_install`
    places that one binary first, so it loads nothing from the payload; it
    depends on Windows DLLs only.
  - `firewall add` in `post_install` and `firewall remove` in `pre_uninstall`,
    for the inbound rules on TCP 17702. Not vital: a refused rule shows as a
    warning, and the desktop page says when one is missing and offers to add
    it. An upgrade keeps the further networks already in the rules
    (docs/gateway.md, "The firewall rules").
  - `remove-web-gateway`, last in `post_install`, below.
  - `sign-in off` in `pre_uninstall`, as the user (`as = "user"`), which clears
    the sign-in value.
- **What an upgrade no longer declares, Forge leaves.** `run_install` in Forge
  v0.4.1 (`src/stub/ops.cpp`) never reads the previous `install.manifest`. A
  payload file, a shortcut or a registry value that the old version declared and
  the new one does not stays on the machine, and the new manifest does not list
  it, so a later uninstall leaves it too. Anything dropped from `installer.toml`
  or from the payload needs code of its own to remove it.
- **`remove-web-gateway` is that code for the web app removed on 2026-12-26.** It
  runs as the installer and is not vital. It removes `revenant-webgate.exe` and
  the fifteen files of `web/` beside it, then the web folders if they are empty;
  the common Start Menu entry "Revenant phone gateway" when it points at
  `revenant-webgate.exe`; and the `HKLM\...\Run` value of the same name when it
  names that program. A fresh install has none of them, and it exits 0. It
  leaves each person's `%LOCALAPPDATA%\Revenant\webgate`, which holds the web
  gateway's certificates and log, and any Windows Firewall rule for
  `revenant-webgate.exe` made by hand or by Windows' own prompt. The
  certificate profile a phone installed stays on the phone until its owner
  removes it.
- **No service, no file associations.** The reasons are in
  `installer.toml`. The short form: the engine holds a GPU and a radio, so it
  runs while somebody is using it rather than as a service, `.wav` belongs to
  whatever already plays audio, and nothing else in the install needs code to run.
  Since v0.1.1 the client starts the engine beside it when nothing answers on
  its port, with `--no-source`, ends it with the window, and reopens the last
  radio; `ui/models/engine_start.h` has the rules. An engine somebody started
  themselves is left alone. WHAT THIS ITEM USED TO SAY, in its second
  sentence: "the engine holds a GPU and a radio and needs a person to start
  it". True of v0.1.0, whose README said to start the engine first.
- **No vocoder plugins.** The engine loads every DLL in a `vocoders` folder
  beside `revenant-engine.exe` at startup, since v0.1.5, and the payload
  carries neither a plugin nor the folder. An
  installed engine looks in `{ProgramFiles}\Revenant\vocoders`, which a person
  creates and fills, as an administrator because it is under Program Files.
  The release job signs nothing that goes there, and the loader trusts that
  folder as far as it trusts the executable beside it:
  `core/decode/vocoder_plugin.h` says why nothing can do better. The radio
  panel's vocoders section lists what the engine loaded and refused.
- **No signal decoder plugins.** On the vocoders' terms in every respect, in
  `{ProgramFiles}\Revenant\signal-decoders`. An update leaves both folders and
  what is in them alone: neither is in the payload, and Forge writes and
  removes only what an installer declares, so nothing in `installer.toml` has
  to name them. An uninstall leaves them too. `docs/plugins.md`, "Signal
  decoder plugins", says what one does.
- **No engine plugins.** The payload carries an empty `plugins` folder beside
  `revenant-engine.exe`. `plugins/CMakeLists.txt` builds none at present; one
  added there must also be named in `scripts/stage-payload.ps1` and in the
  release job's signing list, and `scripts/corresponding_source.py` counts it
  as Revenant's own, with its source in the corresponding-source archive. A
  plugin somebody else adds to `{ProgramFiles}\Revenant\plugins` is
  on the same terms as a vocoder: put there as an administrator and signed by
  nobody here. `docs/plugins.md`. WHAT THIS ITEM USED TO SAY: "No engine
  plugins. The same arrangement for the `plugins` folder beside
  `revenant-engine.exe`, since 2026-10-03: the payload carries neither a
  plugin nor the folder". True until v0.1.8, which shipped
  `plugins\p25trunk.dll`, signed with the executables. That plugin was
  retired for the engine's built-in trunk follower.
- **No speech model.** Whisper's weights, 1.6 GB, are fetched by the engine
  on first use into `%LOCALAPPDATA%\Revenant\models` of whoever turned speech
  to text on, under their own token, and verified there. The installer does
  not carry them and does not check for the space, and no uninstall hook
  touches them: they stay until somebody deletes the folder.
- **Nothing per-user.** The RPC token the client hands `Authenticator.login`
  lives at `%LOCALAPPDATA%\Revenant\rpc-token` and is created by the engine on
  first run under the invoking user's own token. An elevated installer writing
  there would put it in the administrator's profile owned by
  `BUILTIN\Administrators`, which is the failure `as = "user"` exists for and
  which is better avoided than handled.

`upgrade_code` is `d4be342a-9c6c-4c6b-9fd7-848637a79967`, generated on
2026-09-22 before any release and never to change. It keys the stub's
single-instance mutex, so two Revenant installers of any version refuse to run
at once rather than racing over one directory, and a different value in a later
installer would make it a stranger to every earlier one.

This paragraph used to say `upgrade_code` is deliberately absent from
`installer.toml` and has to be chosen before the first release; it has been.

## Signing

Azure Artifact Signing, account and certificate profile `specterpoint`, which
signs as Specter Point Intelligence, LLC. That is the parent organisation and a
Locke Werks product signed by it is correct.

The order is the whole point and the `release` job holds it:

1. Sign the staged payload. `lwforge` hashes payload members into the container
   and the stub extracts them byte for byte, so an unsigned binary going in is
   an unsigned binary on the customer's disk. Signing the finished installer
   does nothing for them.
2. Forge against the signed release stub. That stub becomes
   `.lw\uninstall.exe`, hashed and extracted like any other member and never
   re-signed on the way out.
3. Sign the installer last, after resource stamping and after the container is
   appended, because the signature is what makes the bytes immutable. Appended
   data before the certificate table is inside the Authenticode digest, so this
   order puts the payload under the signature rather than outside it.
4. Verify with `Get-AuthenticodeSignature` and then `lwforge inspect`. The
   second is the check people leave out: it proves the container is still
   readable behind the certificate table rather than orphaned.

Authentication is `AZURE_TENANT_ID`, `AZURE_CLIENT_ID` and
`AZURE_CLIENT_SECRET`: a user principal with a client secret. There is no
federated identity, no OIDC subject and no `azure/login` step, and there is not
going to be one. The first two are repository variables and the third is a
secret on the `release` environment.

The endpoint, the account and the profile come from `signing/signing.env` at
run time rather than being written into the workflow, because that file exists
precisely so the profile name is in one place. It drifted into three different
answers across four other repositories once it was copied.

`signing/metadata.json` and its `ExcludeCredentials` list are for **local**
signing through a script. The action builds its own metadata on the runner. Do
not commit the generated file; `guards` fails the build if it appears.

The `release` job first ran on the v0.1.0 tag, 2026-09-27, and signed
`revenant-engine.exe`, `revenant-ui.exe` and the installer. It now signs
`revenant-engine.exe`, `revenant-rtl-serial.exe`, `revenant-gateway.exe` and
`revenant-ui.exe`, and the check after it expects exactly those four to be
ours and every other binary to keep its publisher's signature. "Release
readiness", "Owed, not blocking", has what was checked.

This paragraph used to read "Nothing has been signed yet. The `release` job
has never run."

## The corresponding sources

`docs/clean-room.md` decided on 2026-09-20 that LGPL-2.1 section 6d and
GPL-3.0 section 6d are both discharged by offering the binary and the sources
from the same designated place. The release page is that place, so the
`release` job publishes `Revenant-<version>-corresponding-source.zip` in the
same `gh release create` as the installer:

- `revenant-<version>-source.zip`, `git archive` of the tagged commit.
- `upstream/libusb-libusb-v1.0.29.tar.gz` and
  `upstream/rtlsdr-rtl-sdr-797f8143266d983c56d8f35d2d442527529dd8a5.tar.gz`,
  the archives vcpkg built from. The second is `osmocom/rtl-sdr` at the commit
  that is also its v2.0.3 tag, pinned by commit in the overlay's portfile.
- `vcpkg-port-libusb/`, libusb's recipe from the vcpkg git tree it was built
  from, with no patches.
- `vcpkg-port-rtlsdr/`, rtlsdr's recipe from `vcpkg-overlays/rtlsdr/` in this
  repository at the tagged commit: the portfile, `dependencies.diff`,
  `library-linkage.diff`, `tools.diff` and `cancel-waits-for-transfers.diff`,
  the last of them Revenant's own change to librtlsdr.
- `SOURCES.txt`, saying what each piece is and how it was checked.

rtlsdr's upstream archive is beyond the decision record's list of libusb's
source, the patches and Revenant's own archive. It is there because the
patches are changes to that base and are not the source of anything without it.

librtlsdr has been built from Revenant's overlay port since 2026-09-23, and
`docs/rtlsdr-provenance.md`, "The librtlsdr the engine links", says why. vcpkg
records an overlay port's origin as NOASSERTION rather than a git tree, so
`corresponding_source.py manifest` finds the recipe under `vcpkg-overlays/`
and refuses it unless every file matches the SHA256 the build recorded, and
`bundle` takes it from git at the commit being archived. Before that date the
rtlsdr recipe was the registry's, v2.0.2 with three patches, fetched from the
vcpkg git tree like libusb's.

The engine job writes `sources.json` from its own vcpkg tree: each copyleft
port's upstream SHA512 and the SHA256 of every file in its recipe, all read
from `vcpkg.spdx.json`. The `package` and `release` jobs download the pieces
and refuse any byte that does not match. The `package` job builds the archive
on every run and keeps it as the `corresponding-source` artifact, so the first
tag is not its first outing. Built locally on 2026-09-22 against the `dev`
tree: 3.0 MB, and every upstream and recipe hash matched. Built again on
2026-09-23 against the `ci` tree with the librtlsdr overlay: 4,372,784
bytes, and every upstream and recipe hash matched, the seven files of the
overlay among them. Built a third time in the release dry run at `b43d763`:
4,673,080 bytes, every hash matched; the `package` job wrote 4,673,075 on
the same commit. The growth since the second build is Revenant's own
source archive.

### Qt and FFmpeg, beside the archive

The client payload conveys Qt 6.8.3 and FFmpeg 7.1 as DLLs, which is
conveying their object code, and both licences ask for the source to be
offered with it. The owner decided on 2026-09-27 to take the same route as
for libusb and rtlsdr, from the same place: every release page carries the
exact upstream source archives, unmodified, as separate assets beside the
corresponding-source archive. For Qt that is GPL-3.0 section 6d, which
LGPL-3.0 incorporates. For FFmpeg it is the second paragraph of LGPL-2.1
section 4: offering the object code from a designated place and equivalent
access to the source from the same place satisfies the requirement to
distribute the source.

They are separate assets rather than members of the zip for two reasons.
They come to 112.5 MB against the zip's 4.7 MB, and an archive published
under its upstream name can be checked by anybody against the hash its
upstream publishes, which a copy inside a zip cannot.

`scripts/client-sources.json` pins each archive by URL, SHA256 and size and
lists the payload files it is the source of. `corresponding_source.py client`
downloads each one, refuses any byte that does not match, and writes it
unchanged beside `SOURCES-client.txt`, which says what each archive is, where
it came from, how it was checked and which payload files it is the source
of. `corresponding_source.py coverage` fails a staged payload that holds a
DLL no pinned archive covers, or that no longer holds a DLL a pin names. The
Visual C++ runtime is the one exception: Microsoft's terms ask for no source.

| Release asset | Bytes | Source of |
| --- | --- | --- |
| `qtbase-everywhere-src-6.8.3.tar.xz` | 48,426,536 | `Qt6Core`, `Qt6Gui`, `Qt6Network`, `Qt6OpenGL`, `qwindows` and the `qgif`, `qico` and `qjpeg` image formats |
| `qtdeclarative-everywhere-src-6.8.3.tar.xz` | 36,503,988 | The fourteen `Qt6Qml*`, `Qt6Quick*` and `Qt6LabsFolderListModel` libraries and the fourteen QML plugins, with the QML modules' other files |
| `qtmultimedia-everywhere-src-6.8.3.tar.xz` | 9,705,340 | `Qt6Multimedia` and `ffmpegmediaplugin` |
| `qtsvg-everywhere-src-6.8.3.tar.xz` | 2,009,072 | `Qt6Svg` and the `qsvg` image format |
| `FFmpeg-n7.1.tar.gz` | 15,881,667 | `avcodec-61`, `avformat-61`, `avutil-59`, `swresample-5`, `swscale-8` |
| `SOURCES-client.txt` | 4,359 | What each of the above is and how it was checked |

**Which Qt modules.** Read from Qt's own SPDX documents under
`C:/Qt/6.8.3/msvc2022_64/sbom`, whose `files` list names what each module
installs. All 40 Qt DLLs in the payload are installed by one of these four:
8 by qtbase, 28 by qtdeclarative, 2 by qtmultimedia, 2 by qtsvg. Nothing
comes from another module. qtshadertools compiles Qt Quick's shaders at
Qt's build time and ships nothing the payload carries.
`coverage --qt` repeats this check against the SPDX documents every time the
client half is staged, so a file filed under the wrong module fails the
build rather than publishing the wrong source.

**That these are the archives the Qt DLLs were built from.** Checked on
2026-09-27:

- Each archive's SHA256 equals the `.sha256` download.qt.io publishes beside
  it, and its MD5 equals the line for it in the directory's `md5sums.txt`.
- Each archive's `.tag` file names the commit it was cut from. For qtbase,
  qtmultimedia and qtsvg that is the commit the module's `v6.8.3` tag points
  to on code.qt.io, read with `git ls-remote`: `c07c2d5a`, `2bf11352` and
  `c75099a7`. qtdeclarative's `.tag` holds `cd56f4a2`, which is not a commit.
  It is the tree object of `2ec235a2`, the commit its `v6.8.3` tag points to,
  so the content is the same.
- The SPDX documents of qtbase, qtdeclarative and qtsvg record the commit
  each module's binaries were built from, and it is the tag's commit in all
  three. `coverage --qt` compares them with the pins on every stage.
  qtmultimedia's document records the repository and version 6.8.3 and no
  commit, so for that one module the match rests on the tag.

**Which FFmpeg, and why that archive.** Qt builds its own FFmpeg for the
binary packages and ships it in `bin/`. The evidence that it is FFmpeg n7.1
built without patches:

- qtmultimedia's SPDX document records its configure line, which includes
  `-DFFMPEG_DIR=C:\FFmpeg-n7.1\build\msvc\installed`.
- Qt's provisioning script for its build machines at the qt5 `v6.8.3` tag,
  `coin/provisioning/common/windows/install-ffmpeg.ps1`, sets
  `$version="n7.1"`, downloads
  `https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n7.1.tar.gz`, checks it
  against SHA1 `f008a93710a7577e3f85a90f4b632cc615164712`, and extracts it to
  `C:\FFmpeg-n7.1`. The MSVC build then runs `configure` and `make install`
  in `build/msvc` with nothing applied in between. The one thing the script
  alters after a build is the Android libraries' dependency names, with
  `patchelf` on the installed output. It touches no source.
- The DLLs agree. `av_version_info` returns `7.1`, `avcodec` is 61.19.100,
  and `avcodec_configuration` returns `--prefix=installed`, then the options
  in the script's `ffmpeg_config_options.txt`, then exactly the flags the
  script appends for MSVC: `--toolchain=msvc --enable-shared
  --disable-static`. A build from a git checkout would report `n7.1`. `7.1`
  is the `RELEASE` file inside the archive.
- The archive downloaded on 2026-09-27 has SHA1 `f008a937...`, the value the
  script pins.

That archive is published, and not ffmpeg.org's `ffmpeg-7.1.tar.xz`, because
it is byte for byte what the build downloaded, and Qt's own pinned SHA1 ties
it to the build. ffmpeg.org's archive packages the same release differently,
and no hash connects it to these DLLs.

What is not certain: the binaries do not record which revision of the
provisioning script prepared the machine that built them. The script at the
`v6.8.3` tag agrees with everything the binaries do record: the path, the
version and the configure line. A different revision would have had to
produce the same three.

**Measured on 2026-09-27.** `corresponding_source.py client` downloaded the
five archives, 112,526,603 bytes, in 8 s. Every SHA256 matched the pin and
FFmpeg's SHA1 matched Qt's, and each file was byte-identical to a separate
manual download earlier the same day. `stage-payload.ps1 -EngineBuildDir
build/dev` staged 199 files from the current tree and its coverage check
passed: 45 DLLs covered, 40 Qt and 5 FFmpeg, 8 Visual C++ runtime DLLs
exempt, every covered file found in its module's SPDX document, and the
recorded commit matching the pin for the three modules that record one.
`THIRD-PARTY-NOTICES-client.txt` now sends a reader to the release page for
both, naming each archive and where it came from.

In CI, the `ui` job's staging runs `coverage --qt` on the workstation where
Qt is installed. The `package` job runs `client --stage dist/stage` on every
build against both halves together and does not upload the result. The
`release` job runs the same command and passes the five archives and
`SOURCES-client.txt` to the same `gh release create` as the installer, after
checking that there are exactly as many archives as are pinned.

## What the first release still owes

The full list, with what the dry run of 2026-09-23 found, is the checklist
under "Release readiness" below. This one was known before it.

**Done, 2026-09-27: the first run of the `release` job**, on the v0.1.0 tag;
"Owed, not blocking" below has the run. It has published every tag since, to
v0.3.14 on 2026-11-02, and each release page carries `Revenant-Setup.exe`,
`Revenant-<version>-corresponding-source.zip`, the five Qt and FFmpeg archives
and `SOURCES-client.txt`, checked on 2026-10-03 with `gh release view`.

WHAT THIS ITEM USED TO SAY. "**The first run of the `release` job.** It has
never run, and the corresponding source step in it is the same command the
`package` job runs on every build."

Keeping Qt as DLLs is the one thing here that could be lost by accident.
Shipping Qt beside the executable is the LGPL-3.0 section 4d(1) route and
discharges the relink obligation without a relink package. Anything that stops
a replaced `Qt6Core.dll` being picked up, a static Qt among them, gives that
away and puts the obligation back.

WHAT THIS SECTION'S FIRST ITEM USED TO SAY, from 2026-09-22 until the
owner's decision of 2026-09-27, under "These two were known before it":
"**The sources of Qt and FFmpeg.** The client payload conveys Qt 6.8.3 and
FFmpeg 7.1 as DLLs, which is conveying their object code, and LGPL-3.0 and
LGPL-2.1 each ask for the corresponding source to be offered with it. The
notices say where each is published upstream, which is the weaker promise
`docs/clean-room.md` describes, a promise about somebody else's hosting. The
corresponding-source archive does not carry either: Qt's source is hundreds of
megabytes per module and both are built by The Qt Company rather than here.
Whether to carry them, or offer them from a mirror this project controls, is a
decision nobody has made, and it comes due at the first tag." The release
page now carries both, as "Qt and FFmpeg, beside the archive" above
describes. The four modules come to 96.6 MB as `.tar.xz` rather than hundreds
of megabytes each.

WHAT THIS SECTION USED TO SAY. It was headed "What the container does not
carry yet" and listed three things blocking the first release: a third-party
notices file, which "does not exist"; the verbatim LGPL texts, with `LICENSE`
"the only licence text in the tree"; and the corresponding sources as a release
artefact. All three were built on 2026-09-22 and are described above. It did
not list the Qt and FFmpeg sources, which were owed the whole time.

## Release readiness

A local dry run of the first public release on 2026-09-23, from a clean
worktree at `b43d763`, with `lwforge.exe` and `lwstub.exe` downloaded from the
Forge v0.4.0 release and both reporting `Valid`. Nothing was signed, tagged,
pushed or published.

### How it was run

1. `scripts/build.ps1 -Preset ci -Gpu 0 -NoTest` and the client's `vs` preset,
   both in the worktree.
2. `corresponding_source.py manifest` over `build/ci/vcpkg_installed`, then
   `bundle`, as the `package` job runs them.
3. `stage-payload.ps1 -Only engine` and `-Only client` into two directories,
   merged, then forged with `--dev`, `lwforge inspect`, and `--check-only
   /O:desktop_shortcut=off`.
4. An install. The shipped config is machine scope and would write an HKLM
   Add/Remove Programs entry and an all-users Start Menu shortcut, so the
   install used a variant forged in scratch from the same staged directory:
   `scope = "user"`, `elevation = "on-demand"`, a different product name,
   `aumid` and `upgrade_code`, and no `revenant-engine.exe` preflight, because
   another checkout's engine was running on the machine. It ran unelevated
   through `runas /trustlevel:0x20000` with `/S /D=<scratch directory>`, and
   the uninstall ran the same way from the `QuietUninstallString`.
5. Both programs started out of the installed directory with `PATH` reduced
   to the three Windows directories.

### Done and verified

| Check | Result |
| --- | --- |
| Corresponding source | 4,673,080 bytes; every upstream SHA512 and recipe SHA256 matched the build. `--self-test` passes for both `corresponding_source.py` and `generate_notices.py` |
| Payload | 199 files, 80,325,761 bytes; both notices files, `LICENSE.txt`, `licenses/LGPL-2.1.txt` and `licenses/LGPL-3.0.txt` present |
| Container | `lwforge inspect` ok, 200 members, `[UNSIGNED DEV BUILD]`; `--check-only` lists the one option, unticked |
| Installed bytes | All 199 files SHA-256 identical to the staged copies; the only additions are `.lw\install.manifest` and `.lw\uninstall.exe` |
| Registration | One HKCU Add/Remove Programs key with version 0.1.0, publisher, URL and quiet uninstall string; one Start Menu shortcut to `revenant-ui.exe`; no desktop shortcut, which is `desktop_shortcut` defaulting off |
| Engine from the install | Synthetic source, `--port 0`, its own `--token-file`, `--duration 60`: listened on `127.0.0.1:18263` and nothing else. One module from the install directory; every other module from `C:\Windows` except three implicit Vulkan layers this machine carries (OBS, TikTok LIVE Studio, Aurora), which are the machine and not the payload. Stopped and confirmed gone |
| Client from the install | `--smoke-seconds 12` offscreen against that engine: 36 modules from the install directory, a connection to the engine in `Established`, exit 0, "loaded and ran without a QML warning". `qoffscreen.dll` came from outside, through `QT_QPA_PLATFORM_PLUGIN_PATH`, because the payload carries `qwindows.dll` alone |
| Qt and FFmpeg | `Qt6*.dll` 6.8.3.0, `avcodec-61` 61.19.100 and the other four beside the executable, which keeps the LGPL-3.0 section 4d(1) route. `THIRD-PARTY-NOTICES-client.txt` names both |
| Icon file | `assets/revenant.ico`: 16, 24, 32, 48, 64, 128 and 256 px, all 32 bpp, PNG-compressed entries; Pillow reads all seven as RGBA |
| Icon in the engine | One `RT_GROUP_ICON`, id 1, its seven images byte-identical to `assets/revenant.ico`; VERSIONINFO 0.1.0.0, Locke Werks |
| Icon in the installer | The same seven images, stamped by `lwforge` from `product.icon` |
| Icon in the README | The header block points at `assets/revenant.ico`. The release badge was added with the install section on 2026-09-27, in the commit the first tag is made on; this row used to say "No release badge, which is right until there is a release" |
| Uninstall | Install directory, Add/Remove Programs key and Start Menu shortcut gone. `PendingFileRenameOperations` 60 entries before and after. One file left, `%TEMP%\lwu847B.tmp.exe`, 489,872 bytes: the stub's copy that finishes the removal, which cannot schedule its own deletion without administrator rights. Forge documents it. An elevated machine-scope uninstall queues it for deletion at the next restart instead. Deleted by hand |
| `FORGE_VERSION` | v0.4.1 in both jobs, moved from v0.4.0 after the second run below. `installer.toml` uses `[[options]]` and `when`, which need v0.3.0, and no hooks, so no key it carries is one either pin would drop. Since 2026-11-02 it declares hooks, whose phases v0.4.0 and v0.4.1 both know |
| Hooks as the user | None declared, so there is nothing to mark `as = "user"`. Nothing in the install writes into a user profile: the RPC token is made by the engine on first run |
| Release job | Now checks `installer.toml`'s version against `cmake/RevenantVersion.cmake`, which only the `package` job did and the `release` job does not wait for, and runs `--check-only` on the signed installer it publishes |

### Blocks a first public release

1. **Done, 2026-09-27: the Qt and FFmpeg source offer.** The owner decided
   to mirror the exact upstream source archives on the release page, beside
   the corresponding-source archive. The `release` job now passes the four Qt
   module archives, FFmpeg's n7.1 archive and `SOURCES-client.txt` to the same
   `gh release create` as the installer, 112,526,603 bytes of archives, each
   checked against the SHA256 pinned in `scripts/client-sources.json`. The
   `package` job fetches and checks the same five on every build, and staging
   fails on a payload DLL no pinned archive covers. Fetched for real on
   2026-09-27: every hash matched, and the coverage check passed on a payload
   staged from the current tree, 45 DLLs covered and every one found in its
   Qt module's SPDX document. "Qt and FFmpeg, beside the archive" above has
   the evidence that these are the archives the DLLs were built from.

   WHAT THIS ITEM USED TO SAY. "**The Qt and FFmpeg source offer.** The
   owner's decision. `docs/clean-room.md`, open item 2, and "What the first
   release still owes" above."
2. **Done, 2026-09-27: M2 closed on the docked layout.** At full load on the
   virtual display the receivers docked in the main window, the default since
   2026-09-23, missed 16 of 7314 refreshes, 0.22%, and the main window with
   them popped out 0.35% over 300 s. The popped-out receiver window missed
   1.32% and the owner closed M2 on the docked layout with that recorded as
   open. `docs/ui-spectrum.md`, "The regression of 2026-09-27, and where M2
   closed", has the runs and the two fixes that brought it down from 5.42%.

   WHAT THIS ITEM USED TO SAY. It was headed "The M2 frame run on a composed
   display, both windows within budget" and said "Not yet met", with the
   owner's run of 2026-09-27 that had CI testing on the same GPU under it.
   Before that it read "**The M2 physical-monitor frame run.** The owner's
   run, on a real display. Nothing offscreen stands in for it."

   The owner decided on 2026-09-27 that the streamed virtual display counts:
   there is no physical monitor here other than a television, which would
   run at 60 Hz and halve the test. The virtual display is composed by DWM
   and paced by a real 120 Hz vsync on the RTX 4090, with the stream's
   encoder on the same GPU, so a pass there is not easier than a pass on a
   panel. What still does not stand in for it is an offscreen run, which
   nothing paces. The first run that day had CI running on this machine for
   the whole of it, because `scripts/frame-budget.ps1` only refused an
   in-progress run and a run with one job waiting for a runner reads as
   queued. The script now refuses both.
3. **Done, 2026-09-27: `revenant-ui.exe` carries the icon and a version
   resource.** `cmake/EmbedVersion.cmake` finds the icon and the template from
   its own directory, so `ui/CMakeLists.txt` can call
   `revenant_embed_version`. Measured on the `vs` build: one `RT_GROUP_ICON`,
   id 1, its seven images byte-identical to `assets/revenant.ico`, and
   VERSIONINFO 0.1.0.0, Locke Werks, "Revenant client". The windows take the
   same file from the Qt resources through `qico.dll`, and a smoke run now
   fails if that icon does not load, checked by running one with `qico.dll`
   moved aside.

   WHAT THIS ITEM USED TO SAY. "`revenant-ui.exe` has no icon and no version
   resource. Measured: no `RT_GROUP_ICON` and an empty VERSIONINFO."
   `EmbedVersion` resolved both files through `CMAKE_SOURCE_DIR`, which in the
   client's own CMake project is `ui/`, and `main.cpp` set no window icon.
4. **Done, 2026-09-27: the `release` environment holds
   `AZURE_CLIENT_SECRET`.** Created through the API with the owner's
   agreement, and `gh secret list --env release` lists the secret.
   `AZURE_TENANT_ID` and `AZURE_CLIENT_ID` are organisation variables visible
   to all repositories. The three values were checked together the same day
   by a client-credentials token request for
   `https://codesigning.azure.net/.default`, which returned 200, and the
   `release` job signed with them on the v0.1.0 tag. This item used to end
   "Nothing has signed with them from CI yet; the first tag is the first
   time."

   WHAT THIS ITEM USED TO SAY. "`AZURE_CLIENT_SECRET` is not set anywhere the
   `release` job can read it." `Locke-Werks/Revenant` had no `release`
   environment (404), no repository secrets, and the organisation listed
   none, so the job's first signing step would have failed.
5. **Done, 2026-09-27: the `release` job signs our two executables and
   nothing else.** The owner decided the Qt, FFmpeg and Visual C++ runtime
   binaries keep their publishers' signatures. The signing step names
   `revenant-engine.exe` and `revenant-ui.exe` through the action's `files`
   input, and the check after it now fails on any binary that is not
   `Valid`, on either of ours not signed by Specter Point, and on anything
   else that is, which is what would catch the step being widened back to the
   folder. Run on a payload staged from `f8bfd8b`: of 55 binaries, 45 signed
   by The Qt Company Oy, 8 by Microsoft, all `Valid`, and the only two
   failures were our two, `NotSigned`, as they are before the step.

   WHAT THIS ITEM USED TO SAY. "The `release` job would re-sign 53 binaries
   that are not ours. Its payload signing step takes every `.exe` and `.dll`
   under `dist/stage`." `signtool sign` without `/as` replaces a signature
   rather than adding one, so the shipped VC runtime and Qt DLLs would have
   carried Specter Point's signature instead of their publishers'.

### Owed, not blocking

- **The Add/Remove Programs icon.** `DisplayIcon` is `.lw\uninstall.exe,0`,
  and the stub it points at has no icon resource (checked on the v0.4.0
  `lwstub.exe`), so Settings shows a generic icon. The uninstaller cannot be
  stamped without breaking its signature, so the fix is in Forge, for example
  a way to point `DisplayIcon` at `revenant-ui.exe` once that carries the
  icon.
- **`restart_manager` offers nothing.** Corrected above and in
  `installer.toml`. Forge's `docs/config-schema.md` still describes the key as
  giving the user an option; that file is Forge's to correct.
- **Done, 2026-09-27, in the commit the first tag is made on: the README's
  install section and release badge.** The section names `Revenant-Setup.exe`,
  `/S`, `/O:desktop_shortcut=on`, how to start the engine, and the source
  archives on the release page.

  WHAT THIS ITEM USED TO SAY. "The README has no install section and no
  release badge. Both are right while there is no release, and both are owed
  at the tag."
- **Done, 2026-09-27: the `release` job's first run, on the v0.1.0 tag at
  `36e6b58`**, run 36345951513. Every step passed. The payload step signed
  two files and the check after it passed, so the other 53 kept their
  publishers' signatures. The published `Revenant-Setup.exe`, 28,796,152
  bytes, downloaded back from the release page: signature `Valid`, signed by
  Specter Point Intelligence, LLC and timestamped by Microsoft, version
  0.1.0.0, and `--check-only` reports 200 payload files, 43 config keys,
  `desktop_shortcut` unticked and all four preflight checks passing. The
  release page carries the installer, the corresponding-source archive, the
  five Qt and FFmpeg archives and `SOURCES-client.txt`.

  WHAT THIS ITEM USED TO SAY. "The `release` job has never run. The first
  tag is its first run."

### The Forge pin, moved to v0.4.1

Forge v0.4.1, released 2026-09-16, reports files an uninstall could not remove
where v0.4.0 dropped them silently, and adds no config keys. A second dry run
the same day, from another worktree at `b43d763`, checked it against this
config before the pin moved:

- The same staged payload forged with the `v0.4.0` and `v0.4.1` release
  assets, all four binaries `Valid`: 28,634,304 and 28,635,560 bytes, and
  `lwforge inspect` listing the same 43 config keys and 200 members from each.
- The per-user variant forged with `v0.4.1` and installed with
  `/S /D=<scratch directory> /O:desktop_shortcut=off`: exit 0 in 2.5 s, all
  199 payload files SHA-256 identical to the stage.
- The engine and the client from that install, as in the first run: the
  engine served 25 s of the synthetic source on a free loopback port with its
  own token file and exited 0, and the client's offscreen smoke against it
  exited 0 while the engine counted 306 spectrum frames sent and 0 dropped.
  The client's settings key held 7 subkeys and 0 values before and after.
- `/uninstall /S` from the `v0.4.1` stub: exit 0, with no file reported as
  left behind. The install directory, the HKCU key and the shortcut were gone.
  The one remaining file was the stub's `%TEMP%` copy, 490,896 bytes, queued in
  `PendingFileRenameOperations` for the next restart because that run was
  elevated.

Both jobs in `.github/workflows/ci.yml` pin `v0.4.1` from the commit that
moved it, and have to move together.

WHAT THIS SECTION'S BULLET USED TO SAY, under "Owed, not blocking": "The pin
stays at v0.4.0 until somebody chooses the move." And the `FORGE_VERSION` row
of "Done and verified" read "v0.4.0 in both jobs". Both were true on the first
run and stopped being true when the pin moved.

