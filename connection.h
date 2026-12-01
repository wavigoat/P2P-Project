#ifndef CONNECTION_H
#define CONNECTION_H

#include "bitfield.h"
#include "messages.h"
#include "tcp.h"
#include <mutex>

// The socket and TCP instance are caller-owned. Only one thread may receive;
// concurrent sends are serialized after the handshake completes.
class Connection {
public:
    Connection(TCP& tcp, int socket);
    // For an incoming connection, pass 0 and validate the returned peer ID.
    int handshake(int localPeerId, int expectedPeerId = 0);
    void sendMessage(const Message& message);
    Message receiveMessage();
    void sendBitfield(const Bitfield& bitfield);

private:
    TCP& tcp_;
    int socket_;
    std::mutex sendMutex_;
};

#endif
