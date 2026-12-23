# DirectPlay 8 on a Mac

Dungeon Siege's multiplayer is written for DirectPlay 8, the network part of
DirectX 8. On Windows that is `dpnet.dll`, today an optional legacy feature. A
Mac has nothing like it, and the game cannot do without it: it finds, hosts
and joins every match through DirectPlay.

So the Mac version has a DirectPlay of its own, in
`pcrecomp/runtime/win32hle/dpnet`. It answers the same calls and sends the
same packets as Microsoft's. The unmodified Windows game sees a Mac's match in
its list, joins it and plays in it, and the other way round.

It is not made for this one game. Other old games that use DirectPlay 8 can
get crossplay the same way: see [For another game](#for-another-game).

## What works

- Finding games on the local network, and joining by address.
- Hosting and joining: Mac with Mac, and both ways between a Mac and GOG's
  original Windows game. The Windows side was tested in CrossOver so far; a
  real PC is still to be tried.
- The lobby, chat, starting together, and joining a match that is running.
- The match itself: heroes and monsters are at the same place, with the same
  health, in both games.

## How it is built

```
the recompiled game     calls IDirectPlay8Client, IDirectPlay8Server and IDirectPlay8Address
dplay8.cpp              those interfaces, the sockets and a network thread
dpnet_session           players, names, joining and leaving      [MC-DPL8CS]
dpnet_link              reliable delivery over UDP               [MC-DPL8R]
dpnet_wire              the packets, and the search for games    [MC-DPLHP]
```

The names in brackets are Microsoft's published protocol documents. The three
lower layers are DPNet, a public-domain library from the
[Freelancer decompilation](https://github.com/Cellcote/Freelancer-Decomp),
with two additions. `dplay8.cpp` was written here.

A host uses the first free UDP port from 2302 to 2400, and listens on 6073
too, where Windows games look for matches.

## What the documents do not say

Following the documents was not enough for Dungeon Siege. These points were
found by comparing with Microsoft's `dpnet.dll` while the original game played
against the Mac version:

- **A server has no client information about itself.** When the game asks for
  it, the answer must be the error `DPNERR_INVALIDPLAYER`. With any other
  answer the host took itself for a guest, and Windows players came into a
  black, empty world.
- **A Windows host answers from every network adapter**, a VPN's too, and some
  of those addresses then ignore whoever wants to join. The Mac tries each
  address it has heard until one answers.
- **A search on the same machine** (127.0.0.1) is answered from the machine's
  network address, not from 127.0.0.1.

One fault looked like the network and was not. The Windows game refused
recompiled copies because of "missing resources". Dungeon Siege compares
checksums of its scripts before it lets anyone in, and it does its arithmetic
in an unusual mode: single precision, always rounded towards zero. The
recompiler rounded to the nearest number, so a few script constants came out
one bit different. pcrecomp now follows the processor mode the game sets.

## For another game

The game must be recompiled with pcrecomp, run on `win32hle`, and use
DirectPlay 8 in its client and server form.

1. Add `dpnet_wire.cpp`, `dpnet_link.cpp`, `dpnet_session.cpp` and
   `dplay8.cpp` to its build, as C++23. `ds-recomp/CMakeLists.txt` shows how.
2. That is all: they register themselves, and the game finds them where it
   looks for DirectPlay.

Not included: the peer-to-peer form (`IDirectPlay8Peer`), groups, moving a
match to a new host, and voice. DirectPlay 7 and older use another protocol.

## Tests

```bash
cmake -S pcrecomp/runtime/win32hle/dpnet -B build-dpnet && cmake --build build-dpnet && build-dpnet/dpnet_tests
sh pcrecomp/runtime/win32hle/dpnet/tests/build_dplay8_selftest.sh
```

The first tests the protocol: the documents' own examples, lost and damaged
packets. The second plays a small server and a client through the interfaces a
game uses; no DirectPlay game may run on that Mac meanwhile. `HLE_DPLOG=1`
makes the game log every network call.

## The documents

- [MC-DPL8R], DirectPlay 8 Protocol: Reliable
- [MC-DPL8CS], DirectPlay 8 Protocol: Core and Service Providers
- [MC-DPLHP], DirectPlay 8 Protocol: Host and Port Enumeration

All three are in Microsoft's
[Open Specifications](https://learn.microsoft.com/en-us/openspecs/windows_protocols/mc-dpl8r/7a35d96c-daca-4311-bc2b-bd6a2f50bf14).
