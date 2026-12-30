# The gateway: revenant-gateway

`revenant-gateway` lets a paired phone or tablet control Revenant and listen to
it over the local network or ZeroTier. It sits beside the engine and is a client
of it on loopback. [gateway-protocol.md](gateway-protocol.md) is what it speaks
to its clients, pairing, limits and the lease included. This page is about the
program: how it starts, what it leaves on the machine and how it treats the
engine.

```
paired client --TLS 1.3 :17702--> revenant-gateway --Cap'n Proto 127.0.0.1:17690--> revenant-engine
```

## Running it

The installer puts `revenant-gateway.exe` beside `revenant-engine.exe`. The
desktop's Phones and tablets page starts it, and has the switch for starting it
at sign-in, which starts off. The switch is the value "Revenant gateway" under
`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, so it is per user.
`revenant-ui.exe --pair` opens that page in a window of its own.

It runs as whoever started it, in their session, with their engine token and
their desktop's settings. It has no window. Started from a terminal it prints
there as well as to its log, though the prompt comes back at once, because it is
a Windows program and not a console one.

| Option | Default | Meaning |
| --- | --- | --- |
| `--port N` | 17702 | TCP port. The firewall rules cover 17702 only |
| `--engine HOST:PORT` | 127.0.0.1:17690 | The engine. One is started only for 127.0.0.1 or `localhost` |
| `--token-file PATH` | the engine's own default | The engine's token, read again on every attempt |
| `--state-dir DIR` | `%LOCALAPPDATA%\Revenant\gateway` | Certificate, paired devices and log |

These do one thing and exit:

| Command | What it does |
| --- | --- |
| `--stop` | Stops running gateways, below |
| `networks` | Prints the further networks that may connect, below |
| `networks add NETWORK`, `networks remove NETWORK` | Changes that list, for the user who runs it |
| `firewall add`, `firewall remove` | Writes or removes the inbound rules, below. Needs elevation |
| `sign-in off` | Removes the sign-in value of the user who runs it |

`--help` also lists the options that are for tests.

**One for each sign-in session and port.** A second start on the same port
writes "already running" to the log and exits with 0. With two people signed in
at once, the first one's gateway holds the port. The second one's says in its
log that it cannot listen, keeps running and tries again every 5 s.

## What it keeps

In the state directory:

- `identity.bin`, the certificate and its private key.
- `devices.bin`, the paired devices: their public keys, names and own settings.
- `networks.txt`, the further networks that may connect, one to a line.
- `gateway.log`, which holds 1 MB, and `gateway.log.1`, the one before it.

The two `.bin` files are protected with DPAPI for the account that wrote them,
and only that account and SYSTEM may open them. One that cannot be read is moved
aside with `.unreadable` on its name. A new certificate or an empty list takes
its place, and every client then has to pair again.

The desktop talks to the gateway over a named pipe, which accepts the account
the gateway runs as and refuses the network. If the pipe cannot be opened the
log says so; clients already paired still work, and a new one cannot pair.

## Networks and the firewall

gateway-protocol.md, "Transport", says which addresses it listens on. It follows
changes: an address that appears or goes, or a network that Windows moves
between Public and Private, takes effect without a restart. The log has a line
for each address it starts or stops listening on.

### Further networks

A paired client is served from the computer's own subnets. One that arrives from
another private network through a router, for example because ZeroTier runs on
the router and not on this computer, is refused until its network is listed:

```
revenant-gateway networks add 10.20.0.0/16
```

The desktop's Phones and tablets page does the same under "Other networks that
may connect". Neither needs an administrator, and a running gateway takes a
change within 5 s without a restart. Removing a network ends the connections
that only it let in.

The list is empty until somebody adds to it. It takes networks from /10 to /32
inside 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16 and 100.64.0.0/10, at most 32,
and nothing else, also when the file is edited by hand. Pairing, TLS and the
limits are the same for these networks. `networks` works on the default state
directory.

When a peer is refused because of its network the log has a line with its
address: once an hour for each address, and at most 20 lines an hour.

### The firewall rules

`firewall add` writes one rule for the local network, "Revenant gateway (local
network)", on Private and Domain networks. While the machine has a ZeroTier
adapter it writes a second, "Revenant gateway (ZeroTier)", for the ZeroTier
adapters only. Both are limited to this executable, TCP 17702 and the local
subnet. Rules under the same names are replaced. The installer runs it, and the
desktop page says when a rule is missing and offers to add it, for example after
ZeroTier was installed later. While Windows Firewall is off the page says
nothing about rules.

Further networks go into both rules when they are named: `firewall add
10.20.0.0/16`. The page names the listed ones when it offers to add the rule.
Without any named, as the installer runs it, the networks already in the rules
stay. The rules are never written from `networks.txt`, because any program of
the user can change that file and the rules are written by an administrator. A
network taken off the list stays in the rules, and the gateway refuses it; to
take it out there too, run `firewall remove` and then `firewall add`.

## The engine

### Start

An idle gateway starts no engine and holds no lease. Its own connection to the
engine only observes, so the desktop can start and use the engine while it runs.
An engine that somebody else started is found and used as it is.

When a client asks for the radio and nothing answers on `--engine`, the gateway
starts the `revenant-engine.exe` in its own folder, with `--no-source`, and the
client waits up to 20 s for it. The desktop's settings for rolling capture and
96 kHz audio are read at each start, and a client's own choice of 96 kHz goes
before the desktop's.

It then opens a radio on that engine: the one last open through this gateway
since the gateway started, else the desktop's last, with the rate, centre, gain
and direct sampling that radio was left at. When the desktop never opened one,
or a client closed the source last, none is opened. Nothing is opened on an
engine the gateway did not start.

### Stop

The gateway stops an engine it started once nobody has held the lease for 10 s.
A desktop on that engine holds the lease too and keeps it running. A client that
asks during the 10 s cancels the stop, and one that asks while the engine is being
ended gets a new one.

It does not wait the 10 s for a client that sends `exit`, or for one that dropped
its connection and did not come back in time. That time is 10 s when the app has
ended as far as the gateway can tell, else 30 s, or 60 s with sound
(gateway-protocol.md, "Linger"). The gateway itself runs on after either.

Stopping ends the engine's Job object, so the engine and anything it started go
together, and the radio and the GPU are free once it has exited. An engine the
gateway started also ends when the gateway does, crash included. An engine it
did not start is never stopped.

### When the engine does not answer

Every call to the engine has a deadline (rpc.md, "Call deadlines"), and none is
made from the thread that serves the clients: they run on one for ordinary
commands and one for slow ones. The gateway probes the engine once a second.
Three probes in a row without an answer mean the engine is gone, and the gateway
connects again. An engine it started that exits while the client that has the
radio is connected is started again, at most every 5 s. While that client is away
it stays down, also when it was ended from the Task Manager, until a client
connects and asks for it. A token the engine refuses is offered again
every 10 s, so a corrected token file needs no restart.

## What it takes from the desktop

The gateway reads what the desktop client stored for the same Windows account
under `HKCU\Software\Locke Werks\Revenant`. A desktop on another computer is not
followed. A client's own values go before these and are kept in `devices.bin`.

| Group | Used for | Read |
| --- | --- | --- |
| `display`, `audio/voiceGainDb` | The `settings` and `mix` events | Every two seconds at most, so a change reaches a connected client within a few |
| `engine/lastSource`, `source` | The radio to open, and what each was left at | When it is needed |
| `radio`, `speech/transcribe` | Noise switches, speech to text | When a client gets the radio, and after an engine restart |
| `detections` | Detection threshold and confidence bars | Then, and when a radio is opened |
| `trunk` | Talkgroup names, rules and follower count | When they are needed |

An engine-wide switch the desktop never stored is not sent, and the engine keeps
what it has. When a client gives the radio up, the noise switches and the
threshold it changed go back to the desktop's, or to the engine's default where
the desktop has none. Speech to text goes back to what the client found.

## Stopping it

`revenant-gateway.exe --stop` asks every running gateway to exit, waits up to
10 s, then terminates those left. Either way an engine a gateway started ends
with it. The installer runs it before an upgrade and before an uninstall. It
does the same for `revenant-webgate.exe`, the web gateway of versions up to
0.12.0.

Each gateway has a stop event of its own, which only its own account,
Administrators and SYSTEM can set. Run elevated, `--stop` reaches every user's
gateway, and terminates only those installed in its own folder: one from
elsewhere is asked and then left. Run as a user it reaches only that user's own.

Exit code 0 means none is left, apart from any of another installation, which
the output counts. It is 1 when one could not be reached or did not end.

Ending `revenant-gateway.exe` in Task Manager also works. Its clients then get
no `bye`.

## Troubleshooting

**A client cannot connect.** Open the desktop's Phones and tablets page. It says
whether the gateway runs, which addresses it listens on and whether a firewall
rule is missing. With no address listed, the network is probably Public in
Windows: Settings, Network and internet, the connection's properties. If
`gateway.log` says the client was refused because it is not in a network that
may connect, add its network ("Further networks", above).

**The first connection takes a few seconds.** The gateway is starting the
engine.

**It uses an engine you did not expect.** It uses whatever answers on
`--engine`. Stop that engine, or point `--engine` and `--token-file` at the one
you want.

**The install fails at the hook that stops the gateway.** A gateway did not end
even when terminated, which usually means a process stuck in a driver. Restart
the computer and run the installer again.
