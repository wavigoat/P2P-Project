Kaitlyn Tran
Maximilian Preble
Wan Qing Weng

P2P File Sharing Project
Language: C++17
Platform: Linux (tested under WSL/Ubuntu). Uses POSIX sockets, so it will not
          build with native Windows compilers. Use WSL, Linux, or macOS.

1. Files
peerProcess.cpp     Main program: startup, listener, outgoing connections,
                    per-connection threads, message handling, choking timers,
                    shutdown.
config.h/.cpp       Reads and validates Common.cfg and PeerInfo.cfg.
connection.h/.cpp   Handshake and length-prefixed message framing over a socket.
tcp.h/.cpp          Thin wrapper over POSIX sockets (listen, accept, connect,
                    sendAll, rcvAll).
messages.h/.cpp     Encode/decode of the 8 protocol message types.
bitfield.h/.cpp     Thread-safe piece bitfield with packed-bit conversion.
fileManager.h/.cpp  Reads and writes pieces of the shared file.
logging.h/.cpp      Writes the required log events to log_peer_<id>.log.
sharedHeaders.h     Shared types: MessageType, CommonConfig, PeerInfo,
                    NeighborState.
Makefile            Builds the peerProcess executable.
Common.cfg          Protocol parameters (demo settings, see section 3).
PeerInfo.cfg        List of peers (demo settings, see section 3).


2. build
From the project directory:

    make

This produces the executable ./peerProcess. It needs g++ with C++17 support
and pthreads. On Ubuntu/WSL:

    sudo apt update && sudo apt install build-essential

To rebuild from scratch:

    make clean
    make


3. Configuration
The Common.cfg and PeerInfo.cfg included here are the demo settings: a 20 MB file, a piece size of 16384 bytes, and six peers.

Common.cfg (one "key value" pair per line):

    NumberOfPreferredNeighbors 2
    UnchokingInterval 5
    OptimisticUnchokingInterval 10
    FileName thefile
    FileSize 20971520
    PieceSize 16384

UnchokingInterval and OptimisticUnchokingInterval are in seconds. The number
of pieces is FileSize / PieceSize, rounded up (the last piece may be shorter).
With these settings the file has 1280 pieces.

PeerInfo.cfg (one peer per line):

    [peer ID] [host name] [listening port] [has file: 1 or 0]

    1001 localhost 6001 1
    1002 localhost 6002 0
    1003 localhost 6003 0
    1004 localhost 6004 0
    1005 localhost 6005 0
    1006 localhost 6006 0

Peer 1001 starts with the complete file and the other five start with
nothing. Peers must be started in the order they appear in this file. Each
peer connects out to every peer listed before it and accepts connections from
every peer listed after it.


4. Running
Each peer keeps its files in a folder named peer_<peerID> in the working
directory, and writes its log to log_peer_<peerID>.log in the working
directory. Logs are appended to, so delete old logs before a fresh run.

Before the first run (from the project directory):

  a) Create the folder for each peer:

         mkdir peer_1001 peer_1002 peer_1003 peer_1004 peer_1005 peer_1006

  b) Put the complete file in the folder of each peer marked "1" in
     PeerInfo.cfg, using the name and exact size from Common.cfg. For
     testing, a random file of the right size works:

         head -c 20971520 /dev/urandom > peer_1001/thefile

     A peer marked "0" starts with no file. Its file is created at full size
     and filled in as pieces arrive.

  c) Remove logs from earlier runs:

         rm -f log_peer_*.log

Then start the peers in PeerInfo.cfg order, one per terminal:

    ./peerProcess 1001
    ./peerProcess 1002
    ./peerProcess 1003
    ./peerProcess 1004
    ./peerProcess 1005
    ./peerProcess 1006

Or start all six from a single terminal:

    for id in 1001 1002 1003 1004 1005; do ./peerProcess $id & sleep 1; done
    ./peerProcess 1006
    wait

A peer that starts before the peers it connects to are listening keeps
retrying, so small delays between starts are fine.

Each peer exits by itself once it and every other peer have the complete
file. On one machine the 20 MB transfer takes roughly half a minute; times
vary.

To run on several machines, put each machine's host name in PeerInfo.cfg, use
the same Common.cfg and PeerInfo.cfg on every machine, put the complete file
in the seed peer's peer_<peerID> folder on its machine, and start the peers in
file order. Make sure the listening ports are reachable between the machines
and are not used by other people on a shared machine.


5. Results
Logs:

    cat log_peer_1001.log

Check that every downloaded file is identical to the original (no output from
cmp means identical):

    for id in 1002 1003 1004 1005 1006; do
        cmp peer_1001/thefile peer_$id/thefile && echo "$id OK"
    done

If a run fails or hangs, stop any leftover processes before trying again:

    pkill peerProcess


6. Log
Each log line is "[date time]: message". The events written are:

  - Peer X makes a connection to Peer Y.
  - Peer X is connected from Peer Y.
  - Peer X has the preferred neighbors [list].
  - Peer X has the optimistically unchoked neighbor Y.
  - Peer X is unchoked by Y.
  - Peer X is choked by Y.
  - Peer X received the 'have' message from Y for the piece N.
  - Peer X received the 'interested' message from Y.
  - Peer X received the 'not interested' message from Y.
  - Peer X has downloaded the piece N from Y. Now the number of pieces it
    has is M.
  - Peer X has downloaded the complete file.

The peer that starts with the file never downloads it, so its log has no
"unchoked by", "choked by", or download lines.