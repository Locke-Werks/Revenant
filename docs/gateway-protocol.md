# Revenant gateway protocol, version 1

This is the protocol between `revenant-gateway`, a process beside the Revenant
engine, and a paired client: a phone, a tablet or any other program. It is
written for anyone writing a client.

[gateway.md](gateway.md) is about running the gateway: its options, its log, and
when it starts and stops an engine.

One client controls the radio at a time. The gateway owns the engine's token
and talks to the engine on loopback. A client never sees the token and never
talks to the engine.

**Status.** The page describes all of version 1, and the gateway serves all of
it: "yes" under "served" is what it answers or sends. The ops are listed in
`tools/gateway/commands.cpp` and in the parts under `tools/gateway/parts`.

- [Transport](#transport)
- [Opening](#opening): `hello`, `pair`, `auth`
- [Messages](#messages)
- [Commands](#commands)
- [Events](#events)
- [Binary frames](#binary-frames)
- [Queues and priority](#queues-and-priority)
- [Limits and rules](#limits-and-rules)
- [Versions](#versions)
- [Test fixtures](#test-fixtures)

## Transport

TLS 1.3 over TCP, port 17702, one connection per client. There is no plain
port and no fallback to an older TLS version. Session resumption and early data
are off, so every connection proves the key again.

The gateway listens on IPv4 only, on each address of a physical Ethernet or
Wi-Fi adapter whose network Windows calls Private or Domain, and on each
ZeroTier address. It serves a peer only when the peer is inside the subnet of
the address it connected to, or inside a further private network that the user
listed (gateway.md, "Further networks"). That list is empty by default. Any
other peer is disconnected before TLS, without a word.

The gateway's certificate is self-signed, ECDSA P-256 with SHA-256, key usage
`digitalSignature`, extended key usage `serverAuth`. It is made once and kept.

**A client must pin it.** The client trusts exactly one thing: the SHA-256 of
the certificate's DER bytes. It learns that fingerprint from the QR code the
desktop shows, field `f` of the [pairing URL](#pair), and stores it with the
pairing. On every connection, the first included, it compares the fingerprint
of the certificate it was given with the stored one and closes the connection,
before sending anything, when they differ. It ignores names, dates and
certificate authorities. A new address or a new network therefore changes
nothing. The fingerprint must not be taken from the connection itself: a client
that accepts whatever certificate it is first shown can be paired with an
impostor.

If the gateway can no longer read its certificate file it makes a new one. Its
fingerprint then differs, and every client has to pair again.

Everything after the handshake is a stream of frames:

| offset | type | meaning |
| --- | --- | --- |
| 0 | u32 | length of what follows, type byte included |
| 4 | u8 | frame type: 0 is JSON, 1 to 4 are binary |
| 5 | bytes | the body |

Integers and floats are little endian everywhere. JSON is UTF-8, one object per
frame. After `auth` or `pair` a frame with an unknown type is skipped; before it,
or with a binary type below from a client, the connection closes. Largest
lengths:

| direction | before `auth` or `pair` succeeds | after |
| --- | --- | --- |
| client to gateway | 4 KiB | 2 MiB |
| gateway to client | 4 KiB | 8 MiB |

A longer frame, or length 0, closes the connection. Only `importMemories` may be
longer than 256 KiB; any other command that is gets `bad_args`.

## Opening

The gateway speaks first.

```json
{"event":"hello","v":1,"min":1,"nonce":"<base64, 32 random bytes>"}
```

`v` is the newest protocol version the gateway speaks and `min` the oldest. The
client answers with `pair` or `auth`. Any other message, one that is not JSON or
has no usable `id`, or nothing for 10 seconds, closes the connection without a
word. Until one of the two succeeds the gateway sends nothing except `hello`,
one error reply and `bye`: no names, no versions of the product, no radio state.

A client gets one try for each connection. After an error reply the gateway
closes, and the next try needs a new connection and its new nonce.

Both messages carry a signature made with the client's own ECDSA P-256 key over
these bytes:

```
"revenant-remote-v1"  00  purpose  00  nonce  fingerprint
```

`purpose` is the ASCII text `pair` or `auth`, `nonce` is the 32 raw bytes from
`hello`, and `fingerprint` is the 32 byte SHA-256 of the certificate the client
saw on this connection. The gateway checks it against its own certificate, so a
signature relayed through another server does not verify. Signatures are SHA-256,
DER encoded, in base64. Public keys are the 65 byte uncompressed point in base64.
Base64 is checked strictly: the standard alphabet, with padding, no spaces.

### pair

The desktop shows a QR code holding one URL:

```
revenant://pair?v=1&h=192.0.2.24&h=198.51.100.24&p=17702&f=<fingerprint>&c=<code>
```

`h` repeats, one for each address the gateway listens on. `p` is the port. `f`
is the certificate fingerprint, 32 bytes, and `c` is 16 random bytes, both
base64url without padding.

```json
{"id":1,"op":"pair","args":{"v":1,"code":"...","name":"My phone","key":"...","sig":"..."}}
```

`code` is `c` as it stands in the URL. `name` is what the desktop shows for this
client. The gateway turns control characters into spaces and cuts the name at
64 bytes of UTF-8.

The code works once, for 10 minutes, and only while the desktop is showing it.
Closing that view cancels it. The gateway compares it in constant time.

The signature is checked before the code. A bad signature neither spends the
code nor says whether the code was right.

A code is spent as soon as a correct one arrives, before the reply is sent. A
client that loses the connection after sending `pair` does not know its device
id yet, so it cannot use `auth` and needs a new code. Pairing again with the
same key is safe: a key that is already paired keeps its device id and gets the
new name.

The reply is that of `auth`.

### auth

```json
{"id":1,"op":"auth","args":{"v":1,"device":"k3v9...","sig":"...","resume":"..."}}
```

`device` is the id from pairing. `resume` is optional: the token of the session
to continue. The reply:

| field | meaning |
| --- | --- |
| `device` | the client's id, which it stores |
| `computer` | the name to show for this computer |
| `v` | the protocol version in force on this connection |
| `hosts` | every address the gateway listens on now, `[{address, network}]`, `network` one of `lan`, `zerotier` |
| `resumed` | true when `resume` matched a live session |
| `resume` | the token for this session, 128 random bits |
| `gateway`, `engine` | product versions |

The client replaces its stored addresses with `hosts` after every success. That
is how it learns the address for a network it was not on when it paired.

### Revoke

`unpair` removes the calling client's own key. The desktop can revoke any
client. Either way the gateway deletes the key, ends that client's session,
sends `bye` with `revoked` and closes. A revoked client gets the error `revoked`
from then on and has to pair again.

### Errors while opening

| `code` | meaning | what a client does |
| --- | --- | --- |
| `code_wrong` | not the code being shown, or none is | ask for a new scan |
| `code_expired` | a code that was shown once and is spent, cancelled or older than 10 minutes | ask for a new scan |
| `revoked` | no such device: its key was removed, or it never was paired | forget the computer, offer pairing |
| `bad_sig` | the signature does not verify, or it or the key is malformed | the same as `revoked` |
| `version` | no version in common; the error carries `v` and `min` | say which side is older |
| `bad_args` | `v` is missing or below 1, or `pair` has no `name` | a fault in the client |
| `busy` | the pairing could not be saved | ask for a new scan; the code is spent |

### Limits while opening

- 8 connections at once that have not authenticated, 4 for one address, and 6
  from addresses no client has authenticated from since the gateway started.
- 60 new connections a minute for one address. 120 a minute in total from
  addresses that have not authenticated since the gateway started.
- 5 wrong codes from one address cancel the code being shown.
- 2 connections for one client. A new authenticated connection replaces the
  older one, which gets `bye` with `replaced`.

A connection over the first two limits, or whose local or remote address is not
on an accepted network, is closed without a message, before the TLS handshake.
A client that sees that waits before it tries again.

## Messages

A command is `{"id", "op", "args"}`. `id` is a whole number from 1 to 2^53
chosen by the client, unique among its commands in flight. `args` may be left
out when there are none. The reply is one of:

```json
{"id":7,"ok":true,"result":{}}
{"id":7,"ok":false,"error":{"code":"refused","message":"The tuner stops at 1766 MHz."}}
```

`message` is a sentence fit to show, in the gateway's words; where the engine said
more, its own text is in the gateway's log. The same holds for the reasons and
faults in events. After opening, `code` is one of `bad_args`,
`unknown_op`, `no_lease`, `no_engine`, `no_source`, `gone` (no such receiver or picture),
`refused` (the engine or the radio said no), `timeout` and `busy`.

The checks come in this order: `unknown_op`, `bad_args`, `no_lease`, then the
rest. A client can therefore tell whether an op is served before it holds the
lease. A message that is not JSON or has no usable `id` cannot be answered and
closes the connection.

An event is `{"event": name, ...}`.

- Frequencies are absolute hertz. An offset is named `offsetHz` or says so.
- A receiver id, `vrx`, is a number the gateway assigns. It stays the same for
  the life of the receiver, including through `setMode`, an engine restart and a
  change between live and replay, although the engine's own id changes. `n` is
  the small number shown to the user, the lowest free from 1.
- Track ids, sample indices, byte counts and Unix nanosecond times are decimal
  strings, because a JSON number loses digits past 2^53. Names ending in `Ns`
  are such times.
- Levels are dBFS.
- `?` marks an optional argument, or a field left out when it has no value. An
  optional argument that is null counts as left out.
- An unknown field or argument is ignored. An unknown op is an error, an unknown
  event is skipped.

**Order.** Commands for one receiver run in order. A slow command, marked S
below, may take up to 60 s and does not hold up any other command. All the rest
answer within 2 s or fail with `timeout`. With 256 commands for the radio
unanswered the next one is `busy`, and one not begun when the client loses the
radio is `no_lease`.

**Undo.** The gateway keeps none. A reply to a command that changes a value
carries the value in force, and `removeVrx` carries the whole receiver, so a
client can put either back.

## Commands

### Session

| op | served | args | result |
| --- | --- | --- | --- |
| `pair` | yes | `v`, `code`, `name`, `key`, `sig` | see [pair](#pair); only as the first message |
| `auth` | yes | `v`, `device`, `sig`, `resume`? | see [auth](#auth); only as the first message |
| `unpair` | yes | none | `{}`, then `bye` |
| `rename` | yes | `name` | `{name}`, as the gateway kept it |
| `pong` | yes | none | no reply; answers `ping` |
| `takeOver` | yes | none | `{held:true}`, after the `lease` and state events of the new session |
| `release` | yes | none | `{}`; gives the engine up at once instead of after the linger |
| `exit` | yes | none | S. `{engine, reason?, holder?}`; `release`, and the engine is ended at once, see [Exit](#limits-and-rules) |
| `foreground` | yes | `on` | `{on}`; off stops spectrum, passband and `meter`, and keeps sound |
| `engineInfo` | yes | none | `{running, startedByGateway, startable, device: {name, driverVersion, vendor}, grid: {channels, tapsPerBranch, decimation}, sourceRateHz, channelRateHz, channelSpacingHz, spectrum: {bins, binWidthHz} or null, realtimeFactor, pacedBy, ringSeconds}`; only the first three when the engine has told nothing yet; `startable` is that this gateway can start an engine, whoever started the present one |
| `restartEngine` | yes | none | S. `{}`; refused unless the gateway started the engine |
| `streamStats` | yes | none | `{audio: [{vrx, framesDropped, dropEvents, backlogFrames, bufferMs?}], decoders: [{vrx, decoder, messagesDropped, backlog}], mix: {lateFrames, realigned, skippedMs?, overranMs?, missingMs?, gaps?}, rows: {sent, replaced}}` |

In `streamStats`, `bufferMs` is how much of the receiver's sound the engine agreed
to keep for the gateway. The rest with a question mark is over the receivers
heard now, since each joined the mix, and absent while the client has no sound:
`skippedMs` came too late to be played, `overranMs` was pushed out of the
gateway's full buffer, `missingMs` was lost inside the engine, and `gaps` counts
the times anything was missing. A gateway up to v0.12.0 sends none of these five.

### Radio

| op | served | args | result |
| --- | --- | --- | --- |
| `listSources` | yes | none | S. `{sources: [source]}`, below |
| `labelSource` | yes | `serial`, `label` | `{serial, label}`; `refused` past 64 labels for a device |
| `openSource` | yes | `uri`; for a recording's `file` also `centerHz`?, `sampleRate`?, `format`? (`cu8 cs8 cs16 cs24 cf32`) | S. the `source` event's fields |
| `closeSource` | yes | none | S. `{}`; every receiver goes with it |
| `setCenter` | yes | `hz` | `{grantedHz, removed}`; `removed` are whole receivers |
| `setGain` | yes | `stage`, `db` | `{stage, grantedDb}` |
| `setGainAuto` | yes | `stage`, `on` | `{stage, on}` |
| `setPace` | yes | `pace`, 0 for as fast as possible, 1 for real time, else 0.1 to 100 | `{pace}`; a file only |
| `setLoop` | yes | `on` | `{on}`; a file only |
| `getCalibration` | yes | none | `{open, key, correctionPpb, dcRemoval, iqCorrection, correctionApplied, persisted, note, deviceCenterHz, measured, blocksMeasured, dcDbfs, gainErrorDb, phaseErrorDeg, imageRejectionDb, iqPlausible}` |
| `setCalibration` | yes | `correctionPpb`?, `dcRemoval`?, `iqCorrection`? | as `getCalibration` |
| `setRadioNoise` | yes | `impulse`?, `comb`?, `spur`? | `{impulse, comb, spur}`, in force |
| `setDetection` | yes | `minConfidence`?, `minMargin`?, `thresholdDb`?, `scope`? (`radio`, `all`), `reset`? (a list of the first three's names) | `{minConfidence, minMargin, thresholdDb, scope, scopes, own}`, in force |

`setDetection` with `scope` `radio`, which is also what it does without one,
keeps a value for the open radio, and with `all` for every radio. `reset` takes
this client's own value back: for the open radio, or with `all` the one for every
radio too. The next one there is then holds, the client's for all radios before
the desktop's, and last the engine's own. `scopes` says for each of the three
whether it is this radio's (`radio`), every radio's (`all`) or nobody's
(`default`), and `own` lists the ones this client has set.

A source in `listSources`:

`{uri, name, backend, serial, label?, index, lowHz, highHz, rates, minRateHz,
maxRateHz, gainStages, offsetTuning, directSampling, upconverter, notes,
unavailable?, saved?}`

- `rates` are the sample rates it offers. When the list is empty, anything from
  `minRateHz` to `maxRateHz` may be asked for.
- `gainStages` is `[{stage, minDb, maxDb, stepsDb, hasAuto}]`.
- `notes` is a list of sentences about this radio.
- `unavailable` is there for a radio that cannot be used, and is the reason,
  such as another program having it open. Its ranges may be 0 and its lists
  empty.
- `saved` is `{uri}`, what this radio was last left at.

### View

| op | served | args | result |
| --- | --- | --- | --- |
| `setView` | yes | `view` (`main`, `lens`), `centerHz`, `spanHz`, `widthPx`, `maxRate`?; or `view`, `on:false` | `{view, on:true, centerHz, spanHz, widthPx, maxRate}`, the view in force; or `{view, on:false}` |
| `history` | yes | `view`, `rows` | `{rows}`, how many follow: the last rows again at this view's place and width, newest first, as spectrum frames with flag 4; 0 when the view is off. `busy` while rows of the last one are still being sent |

Two views may be open. `lens` is the enlarged one used for fine tuning. `widthPx`
is 64 to 8192, `rows` 1 to 1024, `maxRate` 1 to 240 rows a second, of which the
gateway sends 60 at most.

### Receivers

A receiver, wherever one appears:

`{vrx, n, hz, mode, bandwidthHz, lowHz, highHz, grantedLowHz, grantedHighHz,
edgeLimitHz, clamped, clampReason?, squelchDbfs, agcEnabled, demodRateHz,
audioRateHz, transcribe, transcribing, decoders, mix, noise, aft, autoFilter,
replay, openedBy}`

It always has all of these but `clampReason`. `decoders` are the ones
`setDecoders` turned on.

`lowHz` and `highHz` are the edges asked for, signed offsets from `hz`. `mix` is
`{gainDb, muted, solo, spatial}`. `noise` is `{blanker, blankerDb, notches,
autoNotch, reduction, reductionStrength, profile, profileDb, profileAutoLearn,
split}`: the arguments of `setNoise` without `profileLearn` and `profileReset`,
which are actions and have no value to report. `openedBy` is `client`, `other`,
`engine`, or a plugin's name.

| op | served | args | result |
| --- | --- | --- | --- |
| `addVrx` | yes | `hz`, `mode`?, `lowHz`?, `highHz`?, `bandwidthHz`?, `squelchDbfs`?, `noise`?, `mix`?, `replay`?, `n`? | receiver |
| `removeVrx` | yes | `vrx` | the receiver as it was, ready for `addVrx` |
| `tune` | yes | `vrx`, `hz` | receiver |
| `setMode` | yes | `vrx`, `mode` | receiver; edges go to the mode's own |
| `setBandwidth` | yes | `vrx`, `hz`, 0 for the mode's own | receiver |
| `setEdges` | yes | `vrx`, `lowHz`, `highHz` | receiver |
| `setSquelch` | yes | `vrx`, `dbfs`, -200 for open | receiver |
| `setAgc` | yes | `vrx`, `on`, `attackMs`?, `decayMs`? | receiver |
| `setMix` | yes | `vrx`, `gainDb`?, `muted`?, `solo`?, `spatial`?; or `voiceGainDb` alone | `{items, voiceGainDb}`, as the `mix` event |
| `passband` | yes | `vrx`, `on`, `raw`?, `audio`?, `symbols`? | `{vrx, on}`, then passband frames and `passbandInfo` |
| `setNoise` | yes | `vrx`, then any of `blanker`, `blankerDb`, `notches` (`[{offsetHz, widthHz, depthDb, on}]`, 4 at most), `autoNotch`, `reduction`, `reductionStrength`, `profile`, `profileDb`, `profileAutoLearn`, `profileLearn`, `profileReset`, `split` | receiver |
| `setAft` | yes | `vrx`, `on` | receiver |
| `setAutoFilter` | yes | `vrx`, `on` | receiver |
| `setVrxTranscribe` | yes | `vrx`, `choice` (`auto`, `on`, `off`) | receiver |

Modes are `raw am sam nfm wfm usb lsb dsb cw p25p1 dmr dstar tetra`.

### Sound, speech and decoders

| op | served | args | result |
| --- | --- | --- | --- |
| `audio` | yes | `on`, `vrx`? (the one being listened to most), `stereo`? | `{on, vrx, stereo}` |
| `setTranscription` | yes | `on` | S. the `transcriptionStatus` fields |
| `listDecoders` | yes | none | S. `{decoders: [{name, description, input, modes, wideband}], voiceModes}`; `input` is `realAudio` or `complexBaseband`, `voiceModes` is null when the engine does not say |
| `setDecoders` | yes | `vrx`, `names` (48 at most) | `{vrx, decoders}` |
| `widebandDecode` | yes | `decoder`, `on`, `hz`? | `{decoder, on, tap, hz, rateHz}`; only the first two when off |
| `clearBursts` | yes | none | `{}`, after a `bursts` event with `whole` true and an empty list, unless it was empty already |
| `setRdsRegion` | yes | `vrx`, `region` (`rds`, `rbds`) | `{vrx, region}`; `wfm` receivers only |
| `listImages` | yes | none | `{items: [{image, vrx?, decoder, mode, width, height, colour, atMs, complete?}]}`, oldest first |
| `getImage` | yes | `image` | `{image}`, then its rows as image frames |
| `clearImages` | yes | none | `{}` |

### Digital voice and trunking

| op | served | args | result |
| --- | --- | --- | --- |
| `autoDv` | yes | `on` | `{on, follow}`, `follow` as in the `dv` event; turning it on ends following |
| `autoVoice` | yes | `on` | `{on}` |
| `trunkFollow` | yes | `vrx`, `on`, `maxFollowers`? (1 to 16) | `{vrx, on, maxFollowers, autoDv}`; turning it on ends Auto DV |
| `setTrunkRules` | yes | `allow`?, `deny`?, `priority`?, `solo`? (one talkgroup, or null for none); none to read | `{allow, deny, priority, solo, skipped}` |
| `setTrunkAliases` | yes | `items`?: `[{system?, talkgroup, alias}]`, the whole table; none to read | `{items}`, each with all three fields |
| `clearCalls` | yes | none | `{}` |

### Library

| op | served | args | result |
| --- | --- | --- | --- |
| `listRecordings` | yes | `filter`? | S. `{folder?, items: [{uri?, name, bytes, centerHz?, sampleRate?, format?, durationNs?, notes, refusal?, needs?, file?}], recent, truncated}`; `recent` has items of the same shape, last opened first |
| `captureCatalog` | yes | `fromNs`?, `toNs`? | S. `{segments: [{startNs, durationNs, centerHz, sampleRate, bytes, annotations}], gaps: [{fromNs, toNs}], truncated, capturedNs, bytes, rootBytes, inProgress, problems}` |
| `captureSearch` | yes | `fromNs`?, `toNs`?, `lowHz`?, `highHz`?, `minConfidence`?, `minSnrDb`?, `minDurationNs`?, `family`?, `decoder`?, `decoded`? (`[{key, value}]`, 16 at most), `limit`? (500 at most) | S. `{hits: [{startNs, endNs, lowHz, highHz, confidence, snrDb, family, decoder, decoded: [{key, value}], replayUri}], matched, skipped}` |
| `captureOccupancy` | yes | `fromNs`, `toNs`, `bucketNs`, `lowHz`, `highHz` | S. `{buckets: [{startNs, endNs, occupied, captured, hits}]}` |
| `captureSettings` | yes | `on`?, `folder`?, `retainBytes`?, `maxAgeSeconds`?, or none to read | `{on, folder, retainBytes?, maxAgeSeconds?, problems: {folder?, retainBytes?, maxAgeSeconds?}, needsRestart}` |
| `setTimeShift` | yes | `seconds`? (0 to 600, 0 for off), `budgetBytes`? (decimal string, 512 MiB to 16 GiB); none to read | the `timeShift` event's fields; empties the buffer and ends a replay unless nothing changed |
| `startReplay` | yes | `atNs`, `speed`? (1 to 16) | S. as `timeShift` |
| `stopReplay` | yes | none | as `timeShift` |
| `listMemories` | yes | none | `{revision, items, scanLists, presets, path, writable, fault?, unreadable?, overwritten?}` |
| `saveMemory` | yes | `item`, `revision`; an `id` in it replaces that one | S. `{revision, item}` |
| `deleteMemory` | yes | `ids` (1 to 1000), `revision` | S. `{revision, items}`, the ones removed, each with `scanLists` |
| `importMemories` | yes | `name`, `data` (base64), `commit` | S. `{revision, format, added, skipped, problems: [{line?, what, reason}], preview}`; nothing is written while `commit` is false |
| `exportMemories` | yes | `format` (`json`, `chirp`), `ids`? (1 to 20000) | `{name, data, skipped, problems}`; `data` is base64 |

### Settings and plugins

| op | served | args | result |
| --- | --- | --- | --- |
| `setSetting` | yes | `name`, `value`, or null to follow the desktop | `{name, value, source, needsRestart}` |
| `listVocoders` | yes | none | S. `{directory, status, files: [{file, loaded, refusal, detail, offers: [{name, kind, bitCount, pcmFrames, sampleRate, modes}]}]}` |
| `listPlugins` | yes | none | S. `{directory, disabled, status, files: [{file, name, version, loaded, running, refusal, detail}]}` |
| `setPluginReceivers` | yes | `allowed` | S. `{allowed}` |

Settings start as the desktop's own. `setSetting` keeps this client's value in
the gateway, beside its key, and never writes to the desktop's. `source` says
which one is in force, `desktop` or `client`.

| name | value |
| --- | --- |
| `waterfallTheme` | the `id` of one of `themes` |
| `waterfallContrast`, `spectrumRangeFit`, `waterfallPivot` | a number, held to the desktop's limits |
| `spectrumSmoothing` | seconds, 0 for none |
| `voiceGainDb` | 0 to 30 |
| `oledBlack`, `waterfallAutoPivot`, `spectrumFloorSmoothing`, `showAudioStrip` | true or false |
| `floorPinned`, `ceilingPinned` | true or false |
| `floorDb`, `ceilingDb` | dBFS, -300 to 300, to a tenth |
| `highRateAudio` | true for 96 kHz audio in the engine |

Any other name is refused. A gateway up to v0.12.0 serves the first theme,
contrast, range, smoothing and voice gain settings only; an item in the
`settings` event with `settable` true is one that this gateway lets a client
change.

`floorPinned`, `floorDb`, `ceilingPinned` and `ceilingDb` go together. Setting one
makes all four the client's, and null for one gives all four back. While both ends
are pinned they stay at least 1 dB apart: the end that is set gives way.

`highRateAudio` counts when an engine is started. `needsRestart` is true while the
engine that runs was started by the gateway with the other value; `restartEngine`
puts it in force, and nothing else restarts an engine for it. The sound sent to
the client is 48 kHz either way.

## Events

| event | served | fields | sent |
| --- | --- | --- | --- |
| `hello` | yes | `v`, `min`, `nonce` | first on every connection |
| `bye` | yes | `reason` (`revoked`, `replaced`, `stopping`, `silent`, `stalled`, `flood`) | before the gateway closes |
| `ping` | yes | none | every 15 s, or 5 s after silence when `foreground` turns on |
| `lease` | yes | `state` (`held`, `inUse`, `lost`), `holder`?, `since`? | after opening, and on every change |
| `engine` | yes | `state` (`starting`, `up`, `down`), `detail`?, `exitReason`? | when it changes |
| `source` | yes | `open`; when open `uri`, `name`, `backend`, `centerHz`, `rateHz`, `lowHz`, `highHz`, `canRetune`, `live`, `running`, `epoch`, `pace`, `loop`, `realtimeFactor`, `gains: [{stage, inForceDb, auto}]`, `nativeFormat`?, `lengthSamples`? | after opening and when it changes; `inForceDb` is null when it is not known |
| `sourceStats` | yes | `samplesDelivered`, `samplesLost`, `overrunEvents`, `directSampling`, `frontEnd: {state, slope, floorLiftDb}`, `impulse: {on, excised}`, `comb: {on, lock, lines, suppressionDb}`, `spur: {on}`, `peakDbfs`?, `spectrumFramesDropped`? (spectrum frames the engine left out because the gateway was behind, since the source opened; absent before the first view and up to v0.12.0), `capture: {on, segmentsWritten, bytesWritten, blocksDropped, retainedBytes, lastError}` | each second when changed |
| `vrx` | yes | a receiver | for every receiver after opening, and when one changes |
| `vrxRemoved` | yes | `vrx`, `hz`, `cause` (`client`, `outsideSpan`, `callEnded`, `engine`, `sourceClosed`), `reason` | when one goes |
| `vrxStatus` | yes | `vrx`, `audioError`?, `decoder`?, `decoderError`? | when sound fails, and with neither `audioError` nor `decoder` when it recovers; when a decoder ends by itself, with `decoder` and `decoderError`, which says nothing about the sound |
| `meter` | yes | `items: [{vrx, levelDbfs, squelchOpen, dropped}]` | 10 a second for the lead, 4 for the rest, while in the foreground |
| `mix` | yes | `items: [{vrx, gainDb, muted, solo, spatial}]`, `voiceGainDb` | when it changes |
| `passbandInfo` | yes | `vrx`, `notches: [{offsetHz, widthHz, depthDb}]`, `notchAudioOnly`, `carriers: [{offsetHz, widthHz, levelDb, ageSeconds}]`, `audioBinHz`?, `symbols`?, `eye`? | with the first passband frame, then 4 a second at most |
| `detections` | yes | `items: [{id, centerHz, bandwidthHz, snrDb, confidence, marginConfidence, concentration, state, label, labelKind, labelConfidence, mayDrive, symbolRateHz?, hd?, firstSeenNs, lastSeenNs}]`, `thresholdDb`, `noiseFloorDbfs`, `total`, `decisions`; or an empty `items` and `error` | every 500 ms while in the foreground |
| `settings` | yes | `items: [{name, value, source, scope, settable, needsRestart}]`, `themes` | after opening and when one changes |
| `calibration` | yes | as `getCalibration` | after opening and when it changes, every 2 s at most for measured values |
| `aft` | yes | `vrx`, `state` (`noRule`, `yielding`, `noSignal`, `acquiring`, `keyUp`, `averaging`, `jumped`, `locked`, `correcting`), `errorHz` or null | while it is on: after opening and when it changes, 4 a second at most |
| `autoFilter` | yes | `vrx`, `state` (`fitted`), `from`, `to`, each `{lowHz, highHz}` | when it changes the filter |
| `bursts` | yes | `whole`, `items: [{id, hz, bandwidthHz, mode, startNs, endNs?, onAir, snrDb, text?, transcript?, heard?}]`, `removed`?, `total` | after opening whole; then changed rows, at once when a burst starts or ends, otherwise each second at most |
| `rds` | yes | `vrx`, `pi`, `callSign`, `ps`, `rt`, `pty: {code, name}`, `ptyn: {text, corrected}`?, `tp`, `ta`, `music`, `region`, `health: {state, lock, sync, quality, blocksGood, blocksCorrected, blocksDropped}`, `segments: {ps, rt}`, each `{received, total}`, `af: {hz, announced}`, `clock: {year, month, day, hour, minute, offsetMinutes}`?, `eon: [{pi, ps, tp, ta, ptyCode, af}]`?, `oda: [{group, aid, message}]`?, `tmc: {announced, groups, confirmed, heardOnce, payloads}`?, `ews: {groups, text}`?, `refusal`? | for each `wfm` receiver, when it changes, each second at most |
| `decoded` | yes | `vrx` or `tap`, `decoder`, `kind`, `text`, `fields: [{key, value}]`, `sequence`, `droppedBefore`, `atNs`, `startSample`, `endSample`, `sampleRate`, `truncated`? | per message |
| `wideband` | yes | `items: [{decoder, tap, hz, rateHz}]` | after opening whole, and when it changes |
| `widebandEnded` | yes | `decoder`, `tap`, `reason` | when one ends that the client did not stop |
| `transcript` | yes | `vrx`?, `sequence`, `text`, `centerHz`, `lowHz`, `highHz`, `mode`, `confidence`, `noSpeechProb`, `talkgroup`?, `alias`?, `startNs`, `endNs`, `droppedBefore`, `fields`? | per transmission |
| `transcriptionStatus` | yes | `enabled`, `state` (`absent`, `downloading`, `verifying`, `loading`, `ready`, `failed`), `model`, `downloadFraction`?, `queued`, `rejected`, `lastLatencyMs`, `fault`? | after opening and when it changes, each second at most, or twice a second while the model is on its way |
| `image` | yes | `image`, `state` (`open`, `close`), `vrx`?, `decoder`, `mode`, `width`, `colour`, `height`?, `complete`? | when a picture starts or ends |
| `calls` | yes | `whole`, `items: [{id, protocol, system, target, alias?, source, group, encrypted, emergency, frequencyHz, vrx, slot, owner, firstMs, lastMs, state, count}]`, newest first, 500 at most | after opening whole, then changed rows only, 2 a second at most |
| `talkgroups` | yes | the same shape, one per talkgroup or station | the same |
| `trunk` | yes | `on`, `vrx`, `maxFollowers`, `tsbks`, `grants`, `note`?, `fault`?, `calls: [{id, talkgroup, alias?, source?, frequencyHz, encrypted, emergency, vrx, startMs, endMs?, skip?, endReason?}]`, 100 at most, `rules`?: `{allow, deny, priority, solo}` | when it changes; while following, each second at most, apart from the start and the end |
| `dv` | yes | `autoDv`, `autoVoice`, `follow`: `{vrx, maxFollowers}` or null, `maxFollowers` | when it changes |
| `timeShift` | yes | `available`, `oldestNs`, `newestNs`, `capacitySeconds`, `capacityBytes`, `replaying`, `replayNs`?, `speed`?, `limits: {seconds, budgetBytes}` | after opening and when it changes: each second at most while live, about 4 a second during a replay |
| `memories` | yes | `revision` | when the file changes, whoever changed it |

`themes` is `[{id, name, colours}]`, the desktop's waterfall themes. `colours`
is one string of 1536 hexadecimal digits: 256 colours of six digits, RRGGBB,
from the weakest level to the strongest.

`symbols` and `eye` come when `passband` asked for `symbols` and the receiver has
a digital signal to show. `symbols` is `{kind, rateHz, points, ideal, errorRms,
timingOffset, rateErrorPpm}`. `kind` is `levels`, one number in `points` for each
symbol, or `constellation`, I and Q by turns. `ideal` holds the places the
symbols should be at, in the same form. `errorRms` is a fraction of the outermost
of them, `timingOffset` is in symbols, `rateErrorPpm` is the sender's clock
against this one. `eye` is `{traceLength, values}`: traces of `traceLength`
numbers each, one after the other, each two symbols long with the moment of
decision in the middle. 1024 numbers at most in `points` and `ideal` and 4096 in
`values`, to three decimals.

`labelKind` is `analog`, `digital`, `protocol` or `unknown`. `comb.lock` is
`none`, `acquiring` or `locked`.

After opening, the gateway sends `lease`, `engine` and, once the lease is held,
`source`, `settings`, `vrx` for each receiver, `mix`, and what there is of
`calibration`, `aft`, `transcriptionStatus`, `wideband`, `rds`, `bursts`, `dv`,
`trunk`, `calls`, `talkgroups`, `timeShift` and `memories`. A resumed
session gets the same list, so a client never has to guess what it missed.

While the gateway is still starting an engine, a client sees `engine` with
`starting` first, and `lease` when it is known.

## Binary frames

Offsets are from the frame's body, after the type byte. The gateway sends these;
it closes a connection that sends it one.

### Type 1: spectrum row

| offset | type | meaning |
| --- | --- | --- |
| 0 | u8 | view: 0 `main`, 1 `lens` |
| 1 | u8 | flags: 1 a trace follows, 2 this row is from a replay, 4 from `history`, 8 rows are missing before it |
| 2 | u16 | 0 |
| 4 | u32 | sequence, counted per view, `history` rows included |
| 8 | i64 | time, Unix nanoseconds |
| 16 | f64 | first pixel's left edge, Hz |
| 24 | f64 | span, Hz |
| 32 | f32, f32 | level of 0 and level per step, dB, for the row |
| 40 | f32, f32 | the same for the trace |
| 48 | u32 | width in pixels |
| 52 | u8[width] | the row: the greatest bin under each pixel |
| 52 + width | u8[width] | the trace, with flag 1: the mean power under each pixel |

A pixel outside the source's span is 0 and carries no signal. A pixel with
signal is 1 to 255, and its level is `zero + value * step` in dBFS. The gateway
picks `zero` and `step` for each row, so 8 bits cover the levels that row holds.
Rows carry measured levels: colour, contrast, smoothing and scale are the
client's work.

The span is `rateHz` wide around `centerHz`, and a row has a signal in all of it.
The engine's own bins begin half a channel lower, and the gateway puts those at
the top of the band, where they were received. `detections` agree with the rows.

A row from `history` has the time it was received, not the time it was sent, and
has no trace. Replay rows and live rows of one view are told apart by flag 2 and
never mixed in one picture.

### Type 2: sound

| offset | type | meaning |
| --- | --- | --- |
| 0 | u32 | sequence, from 0 at each `audio` on and at each change of `stereo` |
| 4 | i64 | time of the first sample, Unix nanoseconds |
| 12 | u8 | channels, 1 or 2 |
| 13 | bytes | one Opus packet, 48 kHz, 20 ms |

One stream carries the mix of every receiver. Mono is 32 kbit/s, stereo 64.

### Type 3: passband row

| offset | type | meaning |
| --- | --- | --- |
| 0 | u32 | `vrx` |
| 4 | u32 | sequence |
| 8 | i64 | time, Unix nanoseconds |
| 16 | f64 | frequency of the first bin, Hz |
| 24 | f64 | bin width, Hz |
| 32 | f32, f32 | level of 0 and level per step, dB |
| 40 | f32, f32 | the same for the sound's spectrum |
| 48 | u16, u16 | bins, and bins of the sound's spectrum or 0 |
| 52 | u8 | flags: 1 the row before noise processing follows |
| 53 | u8[bins] | the row |
| | u8[bins] | the row before processing, with flag 1 |
| | u8[audio bins] | the sound's spectrum |

The row before processing uses the same level of 0 and step as the row. Here 0
is a level like any other.

On `cw` the first bin does not follow from the receiver's `hz`: the two differ
by the pitch. Use the field.

### Type 4: image rows

| offset | type | meaning |
| --- | --- | --- |
| 0 | u32 | `image` |
| 4 | u32 | first row |
| 8 | u16 | rows in this frame |
| 10 | u16 | flags: 1 rows of this picture were lost before this frame |
| 12 | u32 | width |
| 16 | u8 | colour: 0 grey, 1 RGB |
| 17 | bytes | rows, `width` or `3 * width` bytes each |

A row sent again replaces the earlier one. A row the decoder never delivered is
black once a later one has come.

A frame with 0 rows is an end frame, and its first row is the number of rows
there are. One comes after the last row of a picture, complete or not, and one
after the last row of a `getImage`. A picture that closes while it is being sent
again gets one end frame for both. JSON goes ahead of pictures, so the `close`
event can come before the last rows.

**Missing rows.** The gateway drops new image rows when 48 MiB of them wait for
the client. The picture's next frame then has flag 1, at the latest its end
frame, which is never dropped. This is the same while the picture still arrives
and after it has closed. A client that sees flag 1 marks the picture as missing
rows and sends `getImage`, at once or when it wants the picture whole.

After an accepted `getImage`, frames from before it may still arrive, some with
flag 1. The first frame after the reply whose first row is 0 starts the picture
over: the client drops the mark, then sets it again if that frame or a later one
has flag 1. It does not ask again while it waits for that frame. Rows that arrive
during a `getImage` are part of it or come as live rows, so none is left out.

A picture is whole when its `close` event has come, the last frame received for
it is an end frame whose first row is the event's `height`, and it is not marked.
An end frame with fewer rows is no reason to ask by itself: more follows, or it
has flag 1.

`busy` means an earlier `getImage` has not been handed over yet: ask again after
the next end frame, or after a second. `gone` means the picture is no longer
kept, and the client keeps what it has. A picture that is cleared or pushed out
during a `getImage` ends with an end frame with flag 1, and the next `getImage`
is `gone`.

**After the background or a new connection.** Rows that were waiting or came
meanwhile are not sent and no flag tells of them. The client forgets any
`getImage` it waits for, calls `listImages`, marks every picture in it that it
does not have whole, and asks for them one after another. For a picture that
closed meanwhile, `height` and `complete` are in `listImages`.

**Texts from outside.** What a file, a transmission or a plugin supplies is cut to
a length: a name or a decoded term to 128 bytes, a sentence to 500, a transcript
to 8 KiB, a decoded message to 32 KiB, and less where this page says so. All of
it is valid UTF-8: a byte that is none becomes U+FFFD. Control characters are
spaces, except in what `decoded` has, where they are escaped. A client shows such
a text as it is and never as markup.

## Queues and priority

One connection carries everything, so what waits in the gateway decides what is
late. The gateway has three queues and always sends from the first that is not
empty:

1. Sound, 25 packets. Past that the oldest are dropped.
2. JSON. More than 2000 messages or 4 MiB waiting closes the connection with
   `flood`.
3. Pictures: one row waiting for each view and each passband, a newer row
   replacing it, views and passbands by turns; then image rows and `history`.
   `history` is never dropped. With 48 MiB of image rows waiting new ones are
   dropped, and the picture's next frame says so.

So a client that is slow with a picture gets its sound, replies and events as
before, and no other client waits for it.

About 64 KiB at most sits in the socket at once: the gateway stops writing while
more than that is unacknowledged by the peer's TCP. A picture row can therefore
delay sound by the time 64 KiB takes, 26 ms at 20 Mbit/s. When rows are replaced
throughout a second the gateway halves its row rate, 60 to 30 to 15, and raises
it a step after 5 s without a loss. A client may ask for less with `maxRate`.

A gateway that has heard nothing for 45 s closes with `silent`. One whose client
takes nothing for 2 minutes while something waits for it closes with `stalled`,
also when that client still sends. A client the system has suspended ends like
this in ordinary use. What waited is given up then; the rest is as with any lost
connection: the client stays paired, may connect again at once, and finds its
receivers if it comes back in time. A client that
has heard nothing for 30 s reconnects. A reason a client does not know means the
same as `stopping`.

## Limits and rules

**Lease.** One client or desktop holds the engine. Before a client holds it only
`takeOver`, `unpair`, `rename`, `pong` and `foreground` work; the rest answer
`no_lease`. Opening asks for the engine and never takes it from anybody.
`takeOver` does, and the one that had it gets `lost` with the new holder's name.

`inUse` names the `holder`, and `since` when it is known. `inUse` without a
`holder` means nobody holds the engine now and `takeOver` would get it at once.
The gateway keeps a client that is `inUse` told of changes. `lost` without a
`holder` follows the client's own `release` or `exit`.

**Exit.** `exit` is for a client that is being closed by its user. It gives the
radio up as `release` does, and then ends the engine at once if this gateway
started it. The gateway itself keeps running, so the client can connect again
and gets a new engine when it does. `engine` in the reply is one of:

- `stopped`: the engine was ended, and it is gone when the reply comes.
- `notRunning`: there was none.
- `leftRunning`: it runs on. `reason` is `notStartedHere` when the desktop or
  somebody else started it, and `inUse` when somebody else has claimed it since.
  `holder` names who has it, when somebody does.

`lease` `lost` without a `holder` comes first, then `engine` `down` when no
engine is left, then the reply, usually within a second. The connection stays
open, and the client closes it. The gateway carries the command out also when the
connection ends right after it, so an app that has only a moment left sends it,
then close_notify, and waits for nothing. Only the client that has the radio can
do this; any other gets `no_lease`, which changes nothing. A gateway up to v0.13.2
answers `unknown_op`; a client then sends `release`, after which such a gateway
ends its engine within about 10 s.

**Linger.** When a connection drops, its session keeps the engine for a while.
`resume` within that time continues it: same receivers, same ids, same settings.
After it, the receivers go, and an engine this gateway started is ended at once.
How long depends on how the connection ended:

| how it ended | what it can be | kept for |
| --- | --- | --- |
| nothing arrives any more, until `silent`, `stalled` or an error on this computer | the network is gone or has changed, or the app is suspended | 30 s, 60 s if sound was on |
| close_notify | the app runs and hung up itself, for example to connect over another network | the same |
| the client's system closed or reset it without close_notify, and the client was in the background | the app was ended, or it was suspended and the system took its connections | the same |
| the same, and the client was in the foreground | the app was ended or crashed; one in the foreground is not suspended | 10 s |

"In the background" is what the client last said with `foreground`; a new
connection starts in the foreground. So that the right wait applies, a client
sends `foreground` off when it goes to the background, and close_notify whenever
it closes a connection itself. An app that is ended in the background cannot be
told from one that is suspended. One that still runs there, because it plays
sound, sends `exit` when its system tells it that it is being ended.

A gateway up to v0.13.2 keeps every session for the 30 or 60 s, and the engine for
10 s more.

While the client is away, an engine that ends, also one that the user ends by
hand, is not started again. The client that comes back in time is told `engine`
`down`, then `starting`, and gets its receivers back on a new engine. The engine
of a client that is connected is started again at once.

A client that connects again within the linger without its token, or with an old
one, still finds its receivers. `resumed` is then false, and its views and sound
start off. When another paired client takes over, the receivers, their modes and
their levels pass to it.

**Engine.** When no engine runs, the gateway starts one for the first client that
holds the lease. It ends that engine at `exit`, at the end of a linger, and
otherwise, as after `release`, 10 s after the lease is free. It never stops an
engine it did not start, nor one that somebody else holds.

**Sources.** `openSource` accepts the uris `listSources` names, and the synthetic
scenes with at most 1000 `emitters` and `bursts` and no percent escapes. A file
address is accepted only as `listRecordings` gives it, in `uri` or, with values,
in `file`, and a capture address only as `captureSearch` gives it, with `from`,
`to` and `pace=1`, for a folder the desktop captures to. Labels from `labelSource` and what `saved` reports are kept for each
client in the gateway and never written to the desktop's settings. A radio this
client has not named shows the desktop's label.

**Tuning.** A client sends `tune` and `setCenter` at most 20 times a second and
always sends the last value. A new `tune` for a receiver replaces one still
waiting, and a new `setCenter` replaces a waiting `setCenter`. Every replaced
command still gets a reply, with the value that came into force. `setCenter`
waits for the one already running. A radio loses about 330 ms of samples when
its centre moves.

**Edges.** `lowHz` is below `highHz`, and the two go together. Both are held to
`edgeLimitHz`. `setBandwidth` puts the edges where the mode has them for that
width.

**Noise.** Blanker 3 to 40 dB. Notch 10 to 2000 Hz wide and 3 to 80 dB deep, 4
at most; `notches` replaces the whole list. Reduction 0 to 1. Profile 0 to 20 dB.
`profileLearn` and `profileReset` act once each time they are true. A stage the
receiver's mode does not have is `refused`. `setRadioNoise` acts on the whole
radio. Its switches start as the desktop's, and what a client sets is kept for
that client. The engine does not report the spur canceller, so its value is the
last one the gateway sent.

**Detection.** The gateway sends the 200 strongest tracks in and near the views
and says how many there are in `total`. `thresholdDb` is -60 to 120, in 2500 Hz,
and confidence bars are 0 to below 1. The values start as the desktop's and are
kept for each client. Every reply gives the four in force, whatever was named.
`scope` says whether the values given with it are kept for this radio, the
default, or for all radios, in place of this radio's own; `scope` without a value
is `bad_args`. A source without a serial number keeps them for all. In the reply
`scope` is `radio` when any of the three values in force is this radio's own. A
client's own values are kept for the 32 radios it set last.

**Calibration.** `correctionPpb` is -1000000 to 1000000. What is not named stays
as it is. A new correction changes the name of every frequency, so `source` and
`vrx` follow it. Measured values are rounded, and a small move of one sends no
event; `blocksMeasured` alone never does.

**Pace and loop.** For a recording only; a radio refuses both. Another recording
starts with the loop its address asks for, or none. After an engine restart the
same recording gets the client's pace and loop again.

**Mix.** `gainDb` is -60 to 12. `solo` on any receiver silences those without
it, and `muted` wins over `solo`. `voiceGainDb` is 0 to 30 and applies to
digital voice only. A soft limiter holds the sum under -1 dBFS.

**Stereo.** `audio` with `stereo` true turns the one stream into two channels,
left first. A broadcast station on `wfm` keeps its left and right for as long as
its pilot is received, and goes over to mono and back within a fade when that
changes. Every other receiver is in the middle, at the level it has in mono.

- Without `stereo` the last value of this client stands, and mono is what a
  client that never sent it gets. The value is kept for each paired client and
  not by the receivers, so one that takes over does not inherit it.
- The reply has the form in force. What is heard follows a moment later: the
  stream there was fades out over its last packet, and the next packet is
  sequence 0 of a new stream in the other form. Nothing is left out between
  them. A client starts a new decoder at a sequence of 0 and takes the number of
  channels from the packet, not from the reply.
- The names are as old as version 1. A gateway that serves this answers
  `stereo` true and sends packets with 2 at offset 12. There is nothing else to
  ask it.

**Placing.** `spatial` on a receiver, set with `setMix`, puts it left or right
by its frequency: the low edge of the source's span on the left, its middle
ahead, the high edge on the right, and one outside the span at the nearer edge.
It is meant for headphones, and is the desktop's own; docs/ui-spectrum.md has the
model. It is heard in a stereo stream only. In a mono one it is kept and changes
nothing.

- While any receiver is placed, one that is not is ahead, and a stereo station is
  folded to mono, since one receiver is one place.
- While any is placed, the receiver named by `vrx` in `audio` plays at its full
  level and the others 6 dB under it. When that one is muted, or silenced by
  another's `solo`, or none is named, nothing is turned down.
- Switching it, a retune and another `vrx` glide, within the same stream.

**Trying stereo without a radio.** The engine has a source with a stereo station
that can be tuned like one. With files and ports of its own it disturbs no other
gateway:

    revenant-engine "synthetic:wideband?rate=1200000&center=98000000&stations=wfm@98200000,am@97700000&retune_loss_ms=330"
        --pace 1 --port 17790 --token-file D\token
    revenant-gateway --port 17791 --listen-loopback --no-desktop --engine 127.0.0.1:17790
        --token-file D\token --state-dir D\state --memories D\memories.json
        --admin-pipe \\.\pipe\Revenant-gateway-test

`--listen-loopback` serves the same computer only. A `wfm` receiver on 98200000
has 1000 Hz on the left and 1700 Hz on the right. Decoded, each is more than
20 dB weaker on the other side; in mono both are there. The `am` one on 97700000
has 1000 Hz, the same on both sides, and is stronger on the left once `spatial` is
on. `setCenter` moves the span under the two stations, losing 330 ms as an
RTL-SDR does. `revenant-gateway --stop` ends every gateway on the computer, so
these are better ended by themselves.

**Automatic tuning.** `setAft` keeps a receiver on a drifting signal: the carrier
on `am` and `cw`, the middle of the signal on `nfm` and `wfm`. Other modes have
nothing to aim at; it stays on there, moves nothing and says `noRule`. `errorHz`
is how far the signal is from the receiver's centre, in whole hertz, and null
while there is no estimate. `tune`, `setMode`, `setEdges` and `setBandwidth` hold
it for 3 s, after which it starts again from where the receiver was left. No
`aft` event says that it was switched off: the receiver's `aft` does.

**Automatic filter.** Switching `setAutoFilter` on fits the filter once to the
signal the receiver is on, which takes about half a second. It is not fitted
again until it is switched off and on. Those same four commands drop a fit that
is still measuring. Without a clear signal the filter stays as it is and no event
comes.

Both work while the client is in the background, stay on through a change of mode
and an engine restart, and end with their receiver.

**Speech to text.** One switch for the whole engine. Until a client has used
`setTranscription` the desktop's own setting applies, and when there is none
either the engine is left as it is. The choice is kept for each client and made
again after an engine restart; when the client gives the radio up the switch
goes back to what it was. The first time it is on the engine downloads its
model, and `setTranscription` answers without waiting for that:
`transcriptionStatus` follows it. `auto` takes every mode with speech but `wfm`.
A choice stays with its receiver through `setMode` and an engine restart, and is
not kept beyond the session. `fault` is why speech to text does not work, or the
recogniser's latest error. If the engine ends the transcripts, turning the
switch on again asks for them anew.

A `transcript` comes a second or two after the speech, so its `vrx` may name a
receiver that went up to 30 s ago, and is left out when the receiver is not
known. `startNs` and `endNs` are when it was on the air, during a replay too.
`fields` is what the call's protocol said, such as `nac`, `talkgroup` and
`source`, in the form `decoded` has them.

**Decoders.** `setDecoders` gives the whole list for a receiver. When one cannot
be started, nothing changes and the error is the engine's sentence. Naming one
that has ended starts it again. A decoder with `wideband` true reads the whole
band through `widebandDecode` and no receiver, so its `modes` is empty.

At most 4 run on the whole band. Without `hz` a decoder goes to the one
frequency its signal has, as for GPS or a Bluetooth advertising channel, else to
the radio's centre. `tap` is the gateway's number and stays the same while the
decoder runs. When the centre moves, the decoder pauses and starts again at the
same `hz` 0.3 s after the centre comes to rest. It ends when that is outside the
band, or when the radio is closed or changed. It is started again after an
engine restart.

In `decoded`, a field's `value` is a number, true or false, text, null for a
number that is not finite, a decimal string for a whole number past 2^53, or
`{"hex": "0aff"}` for bytes. `text` is at most 32 KiB, a message 80 KiB before
JSON escaping and 128 fields; `truncated` is true when something was cut. More
than 100 messages a second from one decoder are left out and counted in
`droppedBefore`.

**Bursts.** A burst is one stretch of activity on one frequency anywhere in the
band. It ends when nothing has been detected there for 2 s. The gateway keeps the
list while the client's screen is off. With `whole` true, `items` is the whole
list and replaces what the client has. With `whole` false, put each of `items` in
place of the row with the same `id`, or add it, and delete the rows whose ids are
in `removed`. `total` is the number of rows the client then has. Items are newest
first by `startNs`. The list holds at most 500 rows and 1 MiB: those on the air
first, then those that ended last. An id in `removed` means only that the gateway
has let the burst go to stay within its limits: 500 rows, 1 MiB in total, 24 h
after its end. It never means that the burst was not valid, and a client may keep
it. The end of a burst is told with its `endNs` before it is let go for others. A
row that is still `onAir` is removed only when more than 500 are on the air, when
1 MiB is reached, or when 2000 others have begun since it did, and is then to be
taken as no longer followed. A clear is never told by `removed`: it is an event
with `whole` true and `items` empty, and when the list was empty already there is
only the reply. `endNs` is left out while `onAir` is true. `hz`,
`bandwidthHz` and `snrDb` move while a burst is on the air and do not cause an
event by themselves; `snrDb` is the peak, and 0 for a burst known only from a
receiver that a plugin or another session opened. `mode` is empty until the
signal is labelled. `text` is what decoders read and `transcript` what was said,
1000 bytes each at most. `heard` is who and on what, `[{key, value}]`, 16 at
most, with keys such as `talkgroup`, `source`, `callsign` and `nac`. Another
source or centre ends the bursts on the air and keeps the list. After
`clearBursts`, a signal still on the air comes back as a new burst.

**Auto DV and following** exclude each other: the reply of each says what became
of the other. Auto DV opens a receiver for each digital voice signal that no
receiver covers, and auto voice one for each analog signal on which speech is
heard. Both go on while the client is in the background or, during the linger,
away, and stop at 64 receivers in all. Turning either off leaves its receivers
open. Auto DV closes one of its own, with cause `callEnded`, only when it turns
out to be on a control channel, and never one the client opened or has tuned or
changed. A frequency whose receiver the client removes is left alone until the
switch is turned on anew. While Auto DV is on, plugins open no receivers.

**Following** needs a receiver in `p25p1` on the control channel. It ends by
itself when that receiver goes or changes its mode, or the control channel leaves
the span: `trunk` then has `on` false and says why in `note`, or in `fault` when
the engine refused. `trunkFollow` with `on` false ends following whatever `vrx`
it names. `maxFollowers` in `dv` is what the next `trunkFollow` uses when it
gives none. If the client has refused plugin receivers, following can open none
either.

**Rules** are text: talkgroups in `allow` and `deny`, `talkgroup=priority` in
`priority`, separated by commas or new lines, `#` before a comment. Each is at
most 16384 bytes and 1000 entries. One left out or null stays as it is, and an
empty one clears it. `solo` null ends the solo. `skipped` lists up to 50 entries
that were not understood. `solo` takes the place of `allow`, wins over `deny`,
and ends with the following. Rules, aliases and `maxFollowers` start as the
desktop's, and the client's own are kept in the gateway. `rules` is left out of
`trunk` while it is as last told.

**Aliases.** 2000 at most, `alias` 1 to 128 bytes, `system` at most 64. `system`
is written as in `calls`, such as `NAC 293`; empty means any.

**Calls.** With `whole` true, `items` is the full list and replaces what the
client has; an empty one is a cleared list. With `whole` false, each row replaces
the one with its `id`, or is new. Newest first is highest `id` first, and a
client keeps the 500 highest: rows dropped for room are not announced. `state` is
`live`, `ended` or `granted`, the last a grant on a control channel that no
receiver took. `owner` is the receiver's `openedBy`, empty for a grant. `id` is a
number.

**Digital voice.** The sound of a digital voice receiver is the decoded voice:
silent between calls and for an encrypted call. A mode with no vocoder gives
`audioError` in `vrxStatus`.

**Replay.** Time shift needs a filled buffer and there is no pause. The limits are
kept for each client; until it sets some, the engine's own stay. While nothing is
`available`, `oldestNs` and `newestNs` are `"0"`. Changing the centre empties the
buffer. `atNs` outside what is held means the nearest end. `startReplay` during a
replay moves it, and without `speed` keeps its pace; otherwise `speed` is 1. The
client's own receivers move to the replay and return to live afterwards, under
the same ids; receivers of others stay live. If one cannot move, all stay live
and the command is refused. One that cannot return is removed with cause
`engine`. A receiver added during a replay goes there too, unless `replay` is
given: the reply has it live, and a `vrx` event follows. Another centre, source
or buffer size ends the replay, and so does giving up the radio. After an engine
restart there is no replay. A `startReplay` overtaken by one of these or by
`stopReplay` is `refused`.

During a replay the views carry replay rows only, and `history` gives the
replay's rows. After it, ask for `history` once a row without flag 2 has come: it
holds the live rows of the meantime too. `detections` are always of the live
band. The time in a passband row is when it was sent, in a replay too.

**Recordings.** `listRecordings` lists the folder of the last recording the
desktop opened, without its subfolders, and the recordings the desktop opened
last. `filter` keeps the names with every word in it, in any case. It gives 500
at most, looks at 20000 names at most and for 30 s at most, and `truncated` says
that there are more. An item with a `refusal` has no `uri` and cannot be opened as
it is. Links are neither listed nor opened.

One whose file does not state its centre, rate or format has a refusal until the
desktop has opened it once. Its `needs` names what is missing, as the arguments
of `openSource`: `centerHz`, `sampleRate`, `format`. To open it, send its `file` as
the `uri`, exactly as given, with all of these. `centerHz` is a whole number from 1
to 10^12 and `sampleRate` one from 1 to 10^9; anything else is `bad_args`. A value
the file states too must be the same, or the open is `refused` with the reason, as
it is when one is still missing or the file's length does not fit the format. The
gateway does not keep the values: the item needs them again the next time. An item
with a `refusal` and no `needs` cannot be opened. The three arguments are `refused`
with any other address.

A client can search and replay what the engine captured. `captureCatalog` gives
the newest 2000 segments and gaps, and `captureSearch` the newest hits first. The
engine looks at the oldest 10000 matches of a search, so a search with more needs
a shorter time. `captureOccupancy` gives 2000 buckets at most. `problems` and
`skipped` hold 50 at most. `minDurationNs`, `bucketNs` and `retainBytes` are
decimal strings. No command starts or stops a recording by hand.

`captureSettings` changes the engine's rolling capture and is the only settings
change that also applies to the desktop. It takes effect after `restartEngine`,
which `needsRestart` says. `retainBytes` is 0 for no limit or from 256 MiB, and
`maxAgeSeconds` 0 for no limit or from 60; one the desktop stored and nobody can
read is left out and named in `problems`. The capture deletes what is over its
limits. An engine the gateway starts captures when the desktop's settings say so.
Opening a `replayUri` closes the radio.

**Memories.** The file belongs to the desktop and the gateway together.
`revision` is a text of at most 64 bytes, made from the file's content: compare
it only for equality. It is `0` while there is no file and `unreadable` while the
file cannot be opened. `saveMemory` and `deleteMemory` need the current one;
otherwise they are `refused`, and the `memories` event with the new one comes
first. The gateway looks at the file about once a second. `unreadable` in
`listMemories` counts entries nobody can read, which stay in the file. `writable`
is false, with the reason in `fault`, when the file is read-only, does not parse
or was written by a newer version; every change is then `refused`. The items are
still listed when the file is only read-only.

A memory deleted on one side and changed on the other is kept: a delete with an
old `revision` is `refused`, and a changed item whose memory is gone is saved as
a new one when it is sent whole with the current `revision`.

The gateway never gives the `id` of a deleted memory to another one. A desktop up
to v0.11.0 can, so `saveMemory` does not go by the `id` alone:

- A memory has the `id`, and the item's `createdNs` is left out or of the same
  second: that memory is changed.
- A memory has the `id`, and the item's `createdNs` is of another second: the item
  is another memory and is added beside it, with a new `id`.
- No memory has the `id`: the item is added, under that `id` if it was given out
  before and with a new one if not.

An item with `scanLists`, which only a `deleteMemory` reply has, is a memory put
back. Without `createdNs` it is one that never had any, and where the second is
the same it is the memory with that `id` only if name and frequency are too; else
it is added with a new `id`. So a memory put back a second time, because the first
reply was lost, changes nothing. The reply's `item` always has the `id` the memory
is saved under.

A client puts a memory back by sending the item as it got it, and needs neither
field to change one. Without both, a memory put back under an `id` that such a
desktop has given out again cannot be told from a change; one sent without its
`id` is always added. An `id` is a whole number up to 2^53, too large for 32 bits.

Before its first write to a file a desktop has written, the gateway keeps it as
`memories.before-gateway.json`, and before each import as
`memories.before-import.json`. A write whose copy cannot be made is `refused`.
The message of a refused write names the reason, such as a full disk.

A desktop up to v0.11.0 that is left running writes the file from what it read at
its start, and what clients did since is gone from it. The gateway takes that file
as it is, because it cannot tell what was never seen there from what was deleted
there. It keeps the list from before as `memories.before-older-desktop.json`,
replaced the next time this happens, says so in its log, and sends the `memories`
event. Until the gateway ends, `listMemories` then has `overwritten`, `{atNs,
copy?}`: when that was, and the name of that file, left out if it could not be
written. A gateway that was not running at the time does not notice.

An item is `{id, name, hz, mode, lowHz, highHz, tags, notes, group, notch?,
createdNs?, usedNs?}`. `id` is a decimal string. `lowHz` and `highHz` are
relative to `hz`, and both 0 mean the mode's own. `notch` is `{autoNotch,
notches: [{offsetHz, widthHz, depthDb, on}]}`. Times are kept to the second.

In `saveMemory` only `hz` and `mode` are required. A field left out keeps its
value; `notch` null removes it. A new mode without edges gets that mode's own.
`createdNs` is taken for a new memory only. A new memory with the name and
frequency of another is `refused`. `name` and `group` hold 500 bytes, `notes` 8192, and there may be
64 `tags` of 200 bytes. To undo a delete, send the removed items back one at a
time, the last one first, each with the latest `revision`.

`scanLists` are `{name, kind: "memories", ids}` or `{name, kind: "range", lowHz,
highHz, stepHz, mode?}`. `presets` are `{key, lowHz, highHz, notch, updatedNs?}`.
Both are for reading only. In a removed item `scanLists` is `[{name, position}]`,
empty if it was in none. Every release that serves the memories, from v0.12.0 on,
sends the field; v0.11.0 answers their ops with `unknown_op`. Its presence, even
when empty, tells a client that this gateway never gives the id of a deleted
memory to another one and puts a memory back under its own `id` where that is
still free.

`importMemories` reads the desktop's own file, CHIRP CSV and the other lists the
desktop reads. `name` only helps to tell the format. `data` is at most 2000000
characters and the file at most 10000 memories. It takes no `revision`, because
it only adds, to the file as it then is. `preview` and `problems` hold at most
200 entries; `added` and `skipped` count them all. The items in `preview` have an
`id` once they are written. While one import runs the next is `busy`. A reply
over 3 MiB is `refused`, and so is a change that would make the list longer than
that.

**Files.** `openSource` takes only the addresses under Sources. `captureSettings`
takes only the desktop's capture folder, its default one, the one it had before
the client changed it, or a folder inside one of them. The recordings folder is
not among them, because the capture deletes files where it writes. A client
cannot name any other path.

**Pictures.** `image` is the gateway's own number. It is never used for another
picture while the gateway runs, and stays the same through an engine restart. The
gateway keeps 48 pictures and 64 MiB, 32 MiB for one, and drops the oldest first;
one that was still open is closed with `complete` false. A picture also closes
that way when its receiver, its decoder or the engine goes, and when the
receiver's mode changes and the engine has to make it anew. `vrx` is left out for
a decoder on the whole band. `colour` is `grey` or `rgb`. `atMs` is when the
picture began to arrive, Unix milliseconds. In `listImages`, `complete` is left
out while rows are still coming. The `image` event is sent once, so a client that
comes back uses `listImages`. No rows are sent while the client is in the
background or away. `getImage` sends the picture from its first row until it has
caught up with it, about 2.5 MB a second at most and no faster than the client
takes it. Until its end frame has been handed over the next `getImage` is `busy`.
`clearImages` also drops a picture still being received, whose remaining rows are
not sent.

**RDS.** The gateway reads every `wfm` receiver about once a second, less often
with more than ten, and one it cannot read every 10 s. `pi`, `callSign`, `ps`,
`rt`, `pty`, `tp`, `ta` and `music` are null until received, and so are `ps`, `ta`
and `ptyCode` in `eon`. A character of `ps`, `rt` or `ptyn` that has not arrived
is `·` (U+00B7), which no station can send; `segments` counts the parts that have.
Its `total` is fixed for `ps` and `ptyn`. For `rt` it is the number of parts known
so far, up to the last one received or to the mark that ends the text, and can
grow while a text arrives. So `received` equal to `total` does not yet mean that
an `rt` is whole.
`ptyn.corrected` says some of its characters came through a repaired block and
may be wrong. `health.state` is `stopped`, `retuning`, `noSubcarrier`,
`acquiring`, `syncing` or `decoding`; `lock` is `unlocked`, `acquiring` or
`locked`; `sync` is `hunting`, `preSync` or `synced`; `quality` is 0 to 1.
`af.hz` holds 128 frequencies at most, and `announced` is how many the station
says there are. `clock` is the station's own, in UTC, with its local offset in
minutes. `eon` and `oda` hold 32 at most; in `eon`, `af` is a plain list of
hertz. `group` is a name such as `8A`. `payloads` are the 24 most received
confirmed traffic messages at most, in hexadecimal and not decoded. `refusal`
says why there is nothing to read. The state of a receiver that goes or leaves
`wfm` is no longer valid, and no event says so.

`setRdsRegion` clears what was read when it changes the region. The last choice
is kept for the client and is what new receivers start with; without one it is
`rbds`.

**Plugins.** `directory` is the full path on the computer; `status` and `detail`
name only the folder. `refusal` is a short name such as `load-failed`, null for a
file that loaded, and `detail` is the sentence. 64 files and 32 offers each at
most. `setPluginReceivers` is kept for the client and applied again after an
engine restart. A client that never used it leaves the engine as it is, and one
that refused plugins allows them again when it gives the radio up. While Auto DV
is on, plugins stay off, and `allowed` true takes effect when it ends.

## Versions

`v` counts breaking changes. Fields, ops, events and frame types may be added
without raising it. The gateway speaks its newest version and the one before;
version 1 is the first, so today it speaks only that. The client offers its
newest in `args.v`; the reply's `v` is the lower of the two. With nothing in
common the opening fails with `version` and neither side guesses.

An op the gateway does not know answers `unknown_op`. A client treats that as a
feature this gateway lacks and says so where the feature is.

## Test fixtures

`tests/gateway/fixtures/` holds examples both ends can test against. The gateway's
own code writes them and `test_gateway_core` compares them byte for byte, so they
are what the gateway does. Every key, code, address and name in them is invented.

- `opening.json`: a certificate and its fingerprint, a client key, a device id, a
  code and its URL. `signatures` has signed messages for `pair` and `auth`.
  `cases` has one message each, the state of the code and the pairing before it,
  whether it opens and the error if not; `error` is null with `opens` false where
  the gateway closes without a word. `replies` has the successful reply.
- `commands.json`: `valid` has examples of the served commands with their
  results, `result` null for `pong`, which has no reply. `invalid` has commands
  with the error `code` each gets.
- `events.json`: `valid` has examples of the served events. `skipped` has an
  event from a later version and `tolerated` one with an unknown field: a client
  ignores the first and reads the second.
- `frames/*.bin` with `frames/frames.json`: each binary frame as it is on the
  wire, header included, and the values inside it. `refused` lists frames a
  reader must reject and `skipped` one of an unknown type.
- `sessions/*.jsonl`: recorded exchanges with a real engine on a synthetic
  source, one message a line: `t` in milliseconds, `from` as `client` or
  `gateway`, `type` as the frame type, and `json`, or `bytes`, the length of a
  binary frame. What belongs to one pairing is replaced, as in `<nonce>`. The
  times and numbers are of one run and are not to be compared with.
- `version.txt`: the protocol version and a revision. A gateway change that
  alters a fixture raises the revision in the same commit.
