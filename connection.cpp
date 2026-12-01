#include "connection.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

namespace {
constexpr char HANDSHAKE_HEADER[] = "P2PFILESHARINGPROJ";
constexpr std::size_t HANDSHAKE_SIZE = 32;
// Match the maximum payload accepted by the message encoder and decoder.
constexpr std::uint32_t MAX_MESSAGE_LENGTH = 16 * 1024 * 1024 + 1;

// Read four bytes in network byte order (most significant byte first).
std::uint32_t readU32(const std::uint8_t* bytes) {
    std::uint32_t value = 0;
    int i = 0;
    while (i < 4) {
        value = (value << 8) | bytes[i];
        ++i;
    }
    return value;
}
}

Connection::Connection(TCP& tcp, int socket) : tcp_(tcp), socket_(socket) {
    if (socket < 0) {
        throw std::invalid_argument("Invalid socket");
    }
}

int Connection::handshake(int localPeerId, int expectedPeerId) {
    // An expected ID of zero means the caller will validate the incoming peer.
    if (localPeerId <= 0 || expectedPeerId < 0) {
        throw std::invalid_argument("Invalid peer ID");
    }

    // The zero-initialized message contains the ten required zero bytes.
    std::array<std::uint8_t, HANDSHAKE_SIZE> outgoing{};
    int i = 0;
    while (i < 18) {
        outgoing[i] = static_cast<std::uint8_t>(HANDSHAKE_HEADER[i]);
        ++i;
    }

    // Encode the peer ID in the final four bytes, most significant byte first.
    const std::uint32_t id = static_cast<std::uint32_t>(localPeerId);
    i = 0;
    while (i < 4) {
        outgoing[28 + i] = static_cast<std::uint8_t>(id >> (8 * (3 - i)));
        ++i;
    }

    if (tcp_.sendAll(socket_, outgoing.data(), outgoing.size()) != 0) {
        throw std::runtime_error("Could not send handshake");
    }

    // Both peers send their handshake before receiving the other's handshake.
    std::array<std::uint8_t, HANDSHAKE_SIZE> incoming{};
    if (tcp_.rcvAll(socket_, incoming.data(), incoming.size()) != 0) {
        throw std::runtime_error("Could not receive handshake");
    }
    if (!std::equal(incoming.begin(), incoming.begin() + 18, HANDSHAKE_HEADER) ||
        !std::all_of(incoming.begin() + 18, incoming.begin() + 28,
                     [](std::uint8_t byte) { return byte == 0; })) {
        throw std::runtime_error("Invalid handshake");
    }

    // Reject invalid, self, or unexpected peer IDs.
    const std::uint32_t remoteId = readU32(incoming.data() + 28);
    if (remoteId == 0 || remoteId > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        remoteId == id || (expectedPeerId != 0 && remoteId != static_cast<std::uint32_t>(expectedPeerId))) {
        throw std::runtime_error("Unexpected peer ID in handshake");
    }
    return static_cast<int>(remoteId);
}

void Connection::sendMessage(const Message& message) {
    const auto frame = encodeMessage(message);
    // Keep frames from concurrent senders from interleaving on the socket.
    std::lock_guard<std::mutex> lock(sendMutex_);
    if (tcp_.sendAll(socket_, frame.data(), frame.size()) != 0) {
        throw std::runtime_error("Could not send message");
    }
}

Message Connection::receiveMessage() {
    // The four-byte prefix gives the size of the type and payload.
    std::array<std::uint8_t, 4> lengthBytes{};
    if (tcp_.rcvAll(socket_, lengthBytes.data(), lengthBytes.size()) != 0) {
        throw std::runtime_error("Could not receive message length");
    }
    const std::uint32_t length = readU32(lengthBytes.data());
    if (length == 0 || length > MAX_MESSAGE_LENGTH) {
        throw std::runtime_error("Invalid message length");
    }

    // Read the complete body before validating and decoding the frame.
    std::vector<std::uint8_t> frame(lengthBytes.begin(), lengthBytes.end());
    frame.resize(4 + static_cast<std::size_t>(length));
    if (tcp_.rcvAll(socket_, frame.data() + 4, length) != 0) {
        throw std::runtime_error("Could not receive message body");
    }
    return decodeMessage(frame);
}

void Connection::sendBitfield(const Bitfield& bitfield) {
    // Serialize piece availability as the payload of a bitfield message.
    sendMessage(Message{MessageType::BITFIELD, bitfield.toBytes()});
}
