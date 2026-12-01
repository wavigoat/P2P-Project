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
Common.cfg          Protocol parameters.
PeerInfo.cfg        List of peers.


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
Common.cfg (one "key value" pair per line):

    NumberOfPreferredNeighbors 3
    UnchokingInterval 5
    OptimisticUnchokingInterval 10
    FileName thefile
    FileSize 2167705
    PieceSize 16384

UnchokingInterval and OptimisticUnchokingInterval are in seconds. The number
of pieces is FileSize / PieceSize, rounded up (the last piece may be shorter).

PeerInfo.cfg (one peer per line):

    [peer ID] [host name] [listening port] [has file: 1 or 0]

    1001 localhost 6001 1
    1002 localhost 6002 0
    1003 localhost 6003 0

Peers must be started in the order they appear in this file. Each peer
connects out to every peer listed before it and accepts connections from
every peer listed after it.


4. Running
Each peer keeps its files in a folder named peer_<peerID> in the working
directory, and writes its log to log_peer_<peerID>.log in the working
directory.

Before the first run:

  a) Create the folder for each peer:

         mkdir peer_1001 peer_1002 peer_1003

  b) Put the complete file in the folder of each peer marked "1" in
     PeerInfo.cfg, using the name and exact size from Common.cfg. For
     testing, a random file of the right size works:

         head -c 2167705 /dev/urandom > peer_1001/thefile

     A peer marked "0" starts with no file. Its file is created at full size
     and filled in as pieces arrive.

Then start the peers in PeerInfo.cfg order, one per terminal (or in one
terminal with background jobs):

    ./peerProcess 1001
    ./peerProcess 1002
    ./peerProcess 1003

Example from a single terminal:

    ./peerProcess 1001 &
    sleep 1
    ./peerProcess 1002 &
    sleep 1
    ./peerProcess 1003
    wait

To run on several machines, put each machine's host name in PeerInfo.cfg, use
the same Common.cfg and PeerInfo.cfg on every machine, and start the peers in
file order. Do not use a port that other people on a shared machine may use.


5. Results
Logs:

    cat log_peer_1001.log

Check that a downloaded file is identical to the original (no output means
identical):

    cmp peer_1001/thefile peer_1002/thefile

Stop any leftover processes after a failed or hung run:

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
