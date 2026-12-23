# DPNet: Microsoft's DirectPlay 8 protocol

The DirectPlay 8 network protocol, client/server mode, written from Microsoft's published
specifications ([MC-DPL8R], [MC-DPLHP], [MC-DPL8CS]). `dplay8.cpp` puts it behind the COM
interfaces a game calls (`IDirectPlay8Client`, `IDirectPlay8Server`, `IDirectPlay8Address`), with
UDP sockets and a network thread, so a recompiled game on a host without DirectPlay can host and
join sessions with players who run Microsoft's `dpnet.dll`.

## Where it comes from

`dpnet_wire.*`, `dpnet_link.*`, `dpnet_session.*`, `tests/dpnet_tests.cpp` and `CMakeLists.txt`
are DPNet from the Freelancer decompilation, released into the public domain (The Unlicense):

- repository: https://github.com/Cellcote/Freelancer-Decomp (`src/DPNet/`, notes in `docs/dpnet.md`)
- commit: 3b67a7f39fb5db98c3a6b5f10e3aad6ebaab96fb (master, the repository is archived)

Changes made here:

- `FServer::SetServerInfo`: the server's own name and data go into its name-table entry
  (`IDirectPlay8Server::SetServerInfo`); the original sends that entry without them.
- `FClient::Connect` also takes the other addresses the host was heard at. A CONNECT that brings no answer
  is repeated to the next of them, and the connection is with the address that answers, which need not be
  one that was asked (`GetHost`, `TestHostAddresses`).

## What Microsoft's DirectPlay does that the specifications leave out

Measured against `dpnet.dll` 5.3 with Dungeon Siege; a game may depend on any of it.

- `IDirectPlay8Server::GetClientInfo` answers `DPNERR_INVALIDPLAYER` for the server's own player. Dungeon
  Siege asks it on every `DPN_MSGID_CREATE_PLAYER` and takes whoever has client info for a remote machine:
  a host that got an answer for itself sent itself every call and threw the players who joined out again.
- A host opens one port per network adapter, and a search sent to 127.0.0.1 is answered from all of them.
  Not all of them take a connection from the same machine: the port of a VPN's adapter ignores the CONNECT.
- A caller at 127.0.0.1 is taken for one at the machine's network address and is answered from there.
- The flags in its answer to a search leave out `DPNSESSION_CLIENT_SERVER`.

## Tests

The library's own tests (the specifications' byte dumps, a lossy simulated network, malformed
datagrams) build and run on their own:

    cmake -S pcrecomp/runtime/win32hle/dpnet -B build-dpnet && cmake --build build-dpnet && build-dpnet/dpnet_tests
