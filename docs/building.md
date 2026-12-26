# Building

Windows 11, x64. The versions below are what is installed on the development
machine and what CI runs against.

## Prerequisites

| Tool | Version | Notes |
| --- | --- | --- |
| Visual Studio 2022 | 17.14, toolset v143 | Community is fine. The "Desktop development with C++" workload. |
| CMake | 4.3.4 | Presets version 6, so anything older than 3.28 will not read `CMakePresets.json`. |
| Ninja | any current release | See the trap below. The one on `PATH` is probably the wrong one. |
| LunarG Vulkan SDK | 1.4.350 | `VULKAN_SDK` must be set. `glslangValidator` and `spirv-val` come from here, and since 2026-10-03 the `glslc` that compiles ggml's shaders. |
| vcpkg | at `C:\vcpkg` | `VCPKG_ROOT` must be set. Manifest mode, so dependencies come from `vcpkg.json`. |
| Qt | 6.8.3, kit `msvc2022_64` | The `ui/` build only. The engine, the tools and the tests do not need it and must never find it. |
| Node and npm | Node 22.23.1, npm 10.9.0 on the development machine | The phone web app, below. No minimum is declared (`web/package.json` has no `engines`). Without them everything else still configures and builds. |

C++23, through `/std:c++latest`. `std::expected`, `std::format` and
`std::print` are in use across the engine and the tools. `std::mdspan` is the
convention for sample buffers once there are strided views worth taking, per
docs/conventions.md, and is not used yet. All four are available on MSVC 19.44
under that flag.

Nothing needs to be installed by hand from vcpkg. The toolchain file in the
preset reads `vcpkg.json` and the baseline pinned in
`vcpkg-configuration.json`, and builds what is missing on first configure. That
first configure is slow. Later ones are not.

### whisper.cpp, ggml and the overlay

Speech to text, since 2026-10-03, adds `whisper-cpp` and `ggml` to
`vcpkg.json`, and ggml comes from Revenant's overlay port,
`vcpkg-overlays/ggml`, which `vcpkg-configuration.json` lists after
`vcpkg-overlays/rtlsdr`. The portfile carries the reasoning for each of the
three ways it differs from the registry's port:

- **The source is ggml `b6d1f0f`**, the commit whisper.cpp 1.8.3 was synced
  to, rather than the baseline's ggml of 2025-11-17. That pair aborts in the
  first transcription on `GGML_ASSERT(mask->ne[1] >= GGML_PAD(...))` in
  `ggml_flash_attn_ext`, because the two disagree about padding the attention
  mask. Retire the pin when the baseline moves to a pair that agrees; the
  registry carried whisper-cpp 1.8.6 with ggml 0.11.1 on 2026-10-03.
- **The CPU baseline is pinned**: `GGML_NATIVE` off, AVX, AVX2, FMA, F16C and
  BMI2 on, AVX-512 off. ggml's default tunes to the machine running the
  compiler, and a release built on the 7950X would then die with an illegal
  instruction on every CPU without AVX-512. The configure log's "Adding CPU
  backend variant ggml-cpu" line is where to check what took effect.
- **Vulkan comes from the LunarG SDK, not vcpkg's `vulkan-loader`**, which
  would force a vcpkg-built `vulkan-1.dll` into this static triplet and put its
  headers ahead of the SDK's for the whole tree. So `VULKAN_SDK` has to be set
  for the port build too, and the portfile fails saying so when it is not; it
  passes the SDK's `glslc` to ggml, so shaderc is not built either. OpenMP is
  off, because under MSVC it is `vcomp140.dll`, a DLL the static CRT does not
  carry, and CUDA, Metal, OpenCL and BLAS stay off.

The first configure after this builds ggml's Vulkan backend, which generates
its shader variants and compiles each with `glslc`, and that is most of why it
is slow. An edit to a file under `vcpkg-overlays/ggml` re-runs the
configure and with it vcpkg's install, because
`core/transcribe/CMakeLists.txt` makes the overlay's files configure
dependencies; vcpkg's toolchain watches only the two manifests.

**Each configuration links its own build of the two libraries, by hand.**
Neither package's CMake config states a per-configuration location, so the
first of `lib` and `debug/lib` a search reaches is linked into every
configuration, and the `vs` preset linked the Debug ggml into Release with
LNK2038. `core/transcribe/CMakeLists.txt` sets the debug and release paths of
`whisper`, `ggml`, `ggml-base`, `ggml-cpu` and `ggml-vulkan` explicitly and
fails the configure if either is missing.

whisper.cpp and ggml link into `revenant_transcribe`, a library of its own,
and reach only what links it: `revenant_rpc_server`, and through it
`revenant-engine` and `revenant_rpc_tests`, plus `revenant-loadtest` and
`revenant_transcribe_tests`. Every other test binary and tool links
`revenant_core` as before.

**The model is not part of the build.** `revenant_transcribe_tests`' Whisper
cases need it in `%LOCALAPPDATA%\Revenant\models` of the account running them
and skip, saying so, when it is not there; `REVENANT_REQUIRE_WHISPER=1` turns
that skip into a failure, on `REVENANT_REQUIRE_GPU`'s argument below. Running
the hidden case by name fetches it:

```powershell
build\vs\tests\transcribe\Debug\revenant_transcribe_tests.exe "download the default Whisper model"
```

Turning speech to text on in a running engine does the same. The other
`[.download]` case, "resume a partial download of the default Whisper model",
cuts the first 400 MB of that file into a scratch directory and fetches the
rest again, so it is a test of the resume and not a way to get the model.

**A Debug build can crash inside Vulkan device creation when ggml opens its
device**, about one run in five on the development machine on 2026-10-03:
an access violation in `vkCreateDevice`, through an implicit layer a game
trainer registers (CheatHappens) and into the validation layer the Debug test
fixture enables. Twenty runs with `DISABLE_CH_LAYER=1`, that layer's own off
switch, crashed none. Release contexts enable no validation and the Release
runs did not crash. `tests/transcribe/test_whisper.cpp` has the record.

### The phone gateway and its web app

`tools/webgate` builds `revenant-webgate`, the HTTPS and WebSocket front for
the engine that docs/webgate.md describes. It is part of the main tree and the
`/MT` triplet. Its dependencies are in `vcpkg.json`: `capnproto` with the
`openssl` feature (kj-tls, and the certificate code uses the same OpenSSL) and
`opus`. The AAC encoder for the HLS path is Windows' own Media Foundation
(`MFPlat.dll`, delay-loaded, so a Windows N machine with no Media Foundation
still starts the gateway and its `--stop`).

The phone app in `web/` is TypeScript bundled by esbuild. The `revenant_web`
target builds it as part of `ALL`, in three steps keyed on different inputs:
`npm ci` when `web/package-lock.json` changes, `node build.mjs` into
`build/<preset>/tools/webgate/web-dist` when anything under `web/src` or
`web/static` changes, and a copy to `web/` beside `revenant-webgate.exe` on
every build of the target. `web/dist` and `web/node_modules` are gitignored.

**A tree configured without Node and npm on `PATH` builds a gateway with no
phone app.** `tools/webgate/CMakeLists.txt` finds both at configure time and,
when either is missing, skips the target with one STATUS line. The exe starts
and serves 404s. `scripts/stage-payload.ps1` is where that fails loudly: it
refuses to stage an engine half whose `web/` lacks `index.html`, `app.js`,
`sw.js` or `manifest.webmanifest`. Install Node, reconfigure and build again;
the first configure after that is the one that runs `npm ci`.

`test_webgate` (label `webgate`) is in the `ci` suite and needs no radio. Its
`listSources` case opens a dongle that is attached, to describe it, so it
carries the label `dongle` as well.
`test_webgate_twoprocess` runs the gateway against a real engine, each in its
own process. The web app's own tests are `npm test` from `web/`
(`tsc --noEmit`, then `node test.mjs`). Neither ctest nor `ci.yml` runs them.

### The gateway for paired clients

`tools/gateway` builds `revenant-gateway`, which serves paired clients over TLS
1.3 on TCP 17702 with the protocol in docs/gateway-protocol.md. It is a second
program beside `revenant-webgate`, which remains and has no pairing. It is in
the main tree, uses the same `capnproto`, `openssl` and `opus` ports, and needs
no Node. It drives OpenSSL itself rather than through kj-tls, which has no
switch for turning session resumption and early data off.

Its tests are the `test_gateway_*` binaries, label `gateway`.
`test_gateway_session` runs the gateway in front of a real engine on a synthetic
source and connects to it with the test client in `tests/gateway/client`. The firewall
rules are tested on a stand-in, so no test changes the machine's firewall.
`test_gateway_core` compares the published examples in `tests/gateway/fixtures`
with what the code produces, byte for byte, and
`test_gateway_core "[.write-fixtures]"` writes them again after a deliberate
change.

## Presets

```powershell
cmake --preset vs          # configure
cmake --build --preset vs  # build
ctest --preset vs          # test
```

| Preset | Generator | Config | For |
| --- | --- | --- | --- |
| `vs` | Visual Studio 17 | Debug | Works from any shell, no `vcvars` needed. Use this if in doubt. |
| `dev` | Ninja | Debug | Day to day. Needs an x64 Native Tools prompt. |
| `ci` | Ninja | RelWithDebInfo | What CI builds. `REVENANT_WERROR=ON`, so warnings are errors. |
| `headless` | Ninja | Debug | Configures with the UI excluded and asserts that nothing in `core` can reach Qt. |

Each preset builds into `build/<preset>/`, so they do not collide and you can
keep more than one alive.

`scripts/build.ps1` runs any of them from any shell. It finds `vcvars` itself,
checks `VCPKG_ROOT` and `VULKAN_SDK` are set before it starts rather than
failing halfway through with an unrelated message, and takes a device index:

```powershell
.\scripts\build.ps1                    # configure, build and test dev
.\scripts\build.ps1 -Preset ci         # the same for ci
.\scripts\build.ps1 -Gpu 0             # run the suite against device 0
.\scripts\build.ps1 -Clean -NoTest     # rebuild from scratch, skip the tests
```

The `vs` preset deliberately does not pin a Visual Studio generator version.
dockedconsole pinned one and broke the day a runner moved to a newer Visual
Studio.

`headless` is a real gate, not a curiosity. Qt must never become load-bearing in
`core`, and that requirement does not survive being checked for the first time
late: by then a header is included somewhere quiet and the dependency is
structural. CI runs this on every push.

### Running the suite while the radio is in use

The cases that open the RTL-SDR are labelled `dongle`, so one flag leaves them
out:

```powershell
ctest --preset ci -LE dongle      # everything that does not open the dongle
ctest --preset ci -L dongle       # only the ones that do
```

That replaces the `-E 'dongle|rtlsdr|RTL|consumer that cannot keep up|describing every device'`
pattern people had been typing, which matched by name. On 2026-09-23 it let
through four cases that open the dongle, "tuning reports where the tuner
landed", "a manual gain snaps to a step the tuner has" and the two source
listing cases in `tests/rpc/test_rpc_session.cpp`, and it dropped four that open
nothing, three URI cases and "a recording states the grid it needs and a dongle
does not".

ctest never runs two `dongle` cases at once, even with `-j`: they share
`RESOURCE_LOCK rtlsdr`. Across processes every opener takes the machine-wide
lock `Global\Revenant.RtlSdr` first, the engine included, so a case started
while an engine or a `revenant-cli` is streaming waits up to a minute for the
radio and then skips saying another Revenant process holds it. After one such
skip the rest wait two seconds each for ten minutes, so a run against a busy
radio is not twenty minutes of waiting. `REVENANT_DONGLE_WAIT_S` sets the wait
in seconds, 0 included. docs/ci.md has why it is built this way.

## Two traps, both of which have cost time

**Outside an x64 Native Tools prompt, CMake with the Ninja generator finds the
wrong compiler.** A Strawberry Perl installation puts `C:\Strawberry\c\bin` on
`PATH`, and that directory contains a MinGW-w64 `g++` 13.2.0. With no `cl` in
the environment, CMake's compiler search finds that one and configures happily,
and you get the whole project built with the wrong toolchain against a vcpkg
triplet that does not match it. The symptom is a wall of link errors that look
like a dependency problem.

The `dev`, `ci` and `headless` presets pin `CMAKE_CXX_COMPILER` to `cl` so this
now fails immediately, saying it cannot find the compiler, which is the true
statement. Three ways past it: open an x64 Native Tools prompt, use
`scripts/build.ps1`, which sources `vcvars` for you, or use the `vs` preset,
which needs neither.

**A failed configure poisons the build directory, so fixing the environment is
not enough on its own.** CMake caches the compiler check, and re-running
`cmake --preset dev` from a correct shell reuses the cache and fails again with
the same message, which reads as though the fix did not work. Delete the
directory and configure again:

```powershell
Remove-Item -Recurse -Force build\dev
.\scripts\build.ps1 -Preset dev
```

`scripts/build.ps1 -Clean` does the same thing in one step.

**The only `ninja` on `PATH` also comes from Strawberry Perl.** Same directory,
version 1.12.0. It works, and depending on a Perl distribution for the build
tool is a trap waiting for the day somebody uninstalls Perl. Install a real
Ninja, from the Visual Studio C++ workload, from `winget install Ninja-build.Ninja`,
or from the release on GitHub, and put it ahead of Strawberry on `PATH`.

Check what you are actually getting:

```powershell
(Get-Command cl, ninja, cmake -ErrorAction SilentlyContinue).Source
```

## Choosing a GPU

Device selection is explicit and overridable, because a machine can carry more
than one device and a context that quietly picks "the best one" cannot be
pointed at a particular one to prove a kernel behaves the same there.

`REVENANT_GPU_INDEX` selects the device by index when no explicit index is
passed in code:

```powershell
$env:REVENANT_GPU_INDEX = 0
ctest --preset ci
```

The index is the position in the order Vulkan enumerates physical devices. On
the development machine and on the CI runner, which are the same box:

| Index | Device | Vulkan | Status |
| --- | --- | --- | --- |
| 0 | NVIDIA GeForce RTX 4090, discrete | 1.4.351 | Supported, tested in CI |
| 1 | AMD Radeon integrated graphics, Ryzen 9 7950X | 1.4.315 | **Not supported, not tested** |

Index 1 is still enumerated because the part is still in the machine. Its
driver corrupts the spectrum kernel when dispatches share a submission, which
`docs/fft.md` measured, and on 2026-09-22 it was dropped from CI and from
support. Pointing the suite at it will show failures that say nothing about
this tree.

This section used to say the conformance suite "runs the same kernels against
every device in the machine", and its example set `REVENANT_GPU_INDEX = 1`,
which pointed at the integrated part. Both were true of CI until 2026-09-22.

To list what a machine actually has, build and run `revenant-devices`:

```
build\dev\tools\devices\revenant-devices.exe
[0] NVIDIA GeForce RTX 4090 (NVIDIA, discrete, Vulkan 1.4.351)
[1] AMD Radeon(TM) Graphics (AMD, integrated, Vulkan 1.4.315)
```

`--verbose` adds the vendor and device ids, the driver version and each
device's workgroup limits. It enumerates without opening a device, so it still
answers on a machine where creating a context fails, which is when the question
usually comes up. The Vulkan SDK's `vulkaninfo --summary` lists the same
devices in the same order and is the independent check when an index is in
doubt.

With the variable unset, selection prefers a discrete GPU, then anything else,
and is stable for a given machine. Nothing in CI relies on that:
`build-and-test` and the nightly sweep pin index 0, so a driver update that
reorders enumeration shows up as the wrong device name in the log rather than
as the unsupported part being tested in silence.

### A value the test suite cannot read is an error, not a fallback

`index_from_environment` in `core/gpu/context.cpp` returns an optional, so a
value it cannot parse is indistinguishable there from the variable being
unset, and selection falls back to "pick the best device". On this machine that
is index 0. A run meant for another device would then run the discrete one and
report a green run for a device that was never touched.

The test suite does not accept that. `tests/reference/gpu_fixture.cpp` reads the
variable again with `std::from_chars` and every GPU case fails, with the reason,
on a value it cannot read. It then checks that the device the context opened is
the index that was asked for, so an index that parsed but was not honoured fails
too.

The fixture is the stricter of the two readers, measured by running both forms
over the same strings. `std::from_chars` takes neither leading whitespace nor a
leading `+`, so `" 1"` and `"+1"` select device 1 for the engine and are a
configuration error for the suite. Both agree on `1`, `0` and `01`, and both
reject `one`, `-1` and anything with trailing text.

### `REVENANT_REQUIRE_GPU`

GPU cases skip when no device can be opened, so that a developer without Vulkan
still gets the rest of the suite. On a runner that is the wrong behaviour: a
driver that has quietly died would report a green build having tested nothing on
the device.

Set `REVENANT_REQUIRE_GPU=1` and a missing device is a failure naming the
driver's own message instead of a skip. CI's `build-and-test` sets it. Set it
locally whenever a green run is supposed to mean the kernels were actually
executed.

It does not govern the configuration errors above. Those fail whatever it is set
to, because a skip there is the outcome the variable exists to prevent.

Validation layers default to on in a Debug build and off otherwise. They are the
difference between a descriptive error and a driver hang, so leave them on while
writing a kernel.

## The UI is a second build

`ui/` is its own CMake project, configured separately against a different vcpkg
triplet and a different C runtime. Everything above builds `/MT` against
`x64-windows-static`; the Qt client builds `/MD` against `x64-windows`.
docs/rpc.md has the reasoning, the `dumpbin` measurements behind it, and the
rule about what `core/rpc/client.cpp` is allowed to include.

`REVENANT_BUILD_UI` in the root `CMakeLists.txt` is not the switch for this. It
fails the configure and says to configure `ui/` separately, and it will not
become the switch, because the main tree's cache holds the wrong triplet and
the wrong runtime library. Until 2026-09-20 the message it printed said the
QML client arrives at M2, which stopped being the reason once the client was
built; the refusal was right either way.

From an x64 Native Tools prompt, same as `dev` and `ci`, for the same
Strawberry Perl reason:

```powershell
cmake -S ui -B build\ui -G Ninja `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL `
  -DCMAKE_PREFIX_PATH="C:\Qt\6.8.3\msvc2022_64" `
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build\ui
```

`scripts/build.ps1` drives the presets in `CMakePresets.json` and knows nothing
about this tree. Do not point it here.

Two ways to get it wrong:

- Configuring `ui/` into `build\dev`, or any other main build directory. The
  cache there already holds `x64-windows-static` and `MultiThreaded`, CMake
  reuses both, and the configure succeeds. What comes out is Qt linked against
  the static CRT, which fails at link if you are lucky and at runtime if you
  are not.
- Expecting to link `revenant_rpc_client` from the main build. That library is
  `/MT` and unusable here. `ui/` compiles `core/rpc/client.cpp` and the
  generated schema sources itself. Build the main tree first regardless, since
  that is what proves the schema still generates.

`ui/CMakePresets.json` holds `vs`, `ninja` and `ninja-debug`, all against
`x64-windows` and the dynamic CRT, so `cmake --preset vs` from inside `ui/` is
the short form of the command above. This paragraph used to say `ui/` held
three placeholders, that there was no `ui/CMakeLists.txt`, and that the
commands above were the shape of a build rather than one that runs. All three
were true until the client was built and none is now.

### Running the client from a build tree

Since 2026-09-27 an installed client starts the engine itself: when nothing
answers on 127.0.0.1 at its port and `revenant-engine.exe` sits in the client's
own directory, it starts one with `--no-source`, ends it with the window, and
reopens the last radio it opened. A build tree never meets the second
condition, because `ui/` builds into its own directory and the engine into
`build\<preset>\tools\engined`, so a development client waits for an engine
exactly as it did before. Start one yourself, or stage the payload with
`scripts/stage-payload.ps1`, which puts the two side by side.
`core/launch/engine_start.h` has the rules, and `core/launch/engine_launcher.cpp`
the Job object that ends the engine with the window. They moved there so
`revenant-webgate` starts an engine on the same rules when a phone connects;
`ui/models/engine_start.h` and `engine_launcher.h` forward to them.

The engine loads vocoder plugins from a folder named `vocoders` beside
`revenant-engine.exe` when it starts, which in a build tree is
`build\<preset>\tools\engined\vocoders`, and prints what it loaded and what it
refused. None is built or shipped here; `core/decode/vocoder_plugin.h` is the
loader and `core/decode/vocoder_abi.h` the contract.

### Running the client's tests

From inside `ui/`:

```powershell
cmake --preset vs
cmake --build --preset vs
ctest --preset vs
```

Each configure preset in `ui/CMakePresets.json` has a test preset of the same
name, and each one fails on an empty test set rather than reporting success
with nothing run. The paragraph here used to say `ui/CMakePresets.json` has no
test preset and give the build directory and configuration by hand; that was
true until the presets were added on 2026-09-22.

That is `revenant_ui_tests`: the pieces of the client lifted out of Qt types so
they can be asserted without a window. On 2026-09-22 it was 141 cases in 14
files; on 2026-11-03, counting `TEST_CASE` in the files its source list names,
880 in 86. docs/ci.md says what they cover. It links no Qt: the rule in `ui/CMakeLists.txt` is that
anything pulled out for a test goes in a header or a `.cpp` with no Qt type in
it, so a test target that started linking Qt would be the sign that rule had
been broken. The target is skipped, with a message, when Catch2 is missing from
the `x64-windows` triplet; `revenant-ui` itself still builds.

CI runs this as the `ui` job. Until 2026-09-20 nothing did, and the engine
tree's suite says nothing about the client, which links no part of the engine
and reaches it over a socket. docs/ci.md lists what that job covers and, file
by file, what it does not.

### The two-process smoke test

`tests/twoprocess` is a third CMake project, for the reason `ui/` is one: it
builds `core/rpc/client.cpp` `/MD` into a small client, and one cache cannot
hold both runtimes. It has two tests. `two_process_smoke` starts
`revenant-engine` from the root tree on a synthetic source, reads the port it
prints, and runs the client against it in a separate process.
`two_process_no_source`, since 2026-09-27, starts it with `--no-source`, the
way the client starts one, and has the client open a synthetic scene, close it
and open it again, failing if the engine exits along the way. WHAT THIS
PARAGRAPH USED TO SAY: "Its one test starts `revenant-engine` from the root
tree on a synthetic source". The second arrived with "Let revenant-engine start
with no source open". Both list the sources, which opens an attached dongle to
describe it, so both carry the label `dongle`. From inside `tests/twoprocess`, with the root tree built:

```powershell
cmake --preset vs -DREVENANT_ENGINE=..\..\build\ci\tools\engined\revenant-engine.exe
cmake --build --preset vs
$env:REVENANT_GPU_INDEX = 0
ctest --preset vs
```

`REVENANT_ENGINE` defaults to `build/ci`'s engine, and the configure warns if
nothing is there. The test needs a GPU, because the engine does. On 2026-09-22
against a `dev` engine it logged in, listed 2 sources, took 22 spectrum frames
of 8192 bins and 8 audio chunks from an NFM receiver, and passed in 1.9 s. CI
runs it as the `two-process` job against the engine `build-and-test` staged.

## Packaging and signing

docs/packaging.md is the whole of it: what the installer carries, how to build
one locally, and the order the release job signs in. This section is the two
sentences somebody looking for a certificate needs.

The `release` job in `.github/workflows/ci.yml` signs, on a `v*` tag, and has
signed every release from v0.1.0 on 2026-09-27 on: `revenant-engine.exe`,
`revenant-rtl-serial.exe`, `revenant-webgate.exe`, `revenant-ui.exe` and the
installer, with `revenant-gateway.exe` on the list since 2026-12-25. `package` produces an unsigned development
installer on every build. Nothing built locally is signed unless somebody signs
it.

WHAT THIS PARAGRAPH USED TO SAY: "Nothing is signed yet. The `release` job in
`.github/workflows/ci.yml` can sign and has never run". It first ran on the
v0.1.0 tag.

The scaffold is in place: `signing/signing.env` holds the endpoint, account and
certificate profile, and `scripts/New-SigningMetadata.ps1` generates
`signing/metadata.json` from it.

```powershell
./scripts/New-SigningMetadata.ps1 -Force
```

The generated file is gitignored and CI fails if it is ever committed, which is
how the profile name stays in one place. Signing authenticates with
`AZURE_TENANT_ID`, `AZURE_CLIENT_ID` and `AZURE_CLIENT_SECRET` from the
environment and nothing else; the `ExcludeCredentials` list in
`signing/metadata.json.in` is what forces that. Do not go looking for a
federated identity, there is not one.
