#include "../connection.h"
#include <cassert>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {
std::vector<unsigned char> input, output;
std::size_t offset = 0;
}
int TCP::sendAll(int, const void* data, size_t length) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    output.insert(output.end(), bytes, bytes + length);
    return 0;
}
int TCP::rcvAll(int, void* data, size_t length) {
    if (length > input.size() - offset) return -1;
    std::memcpy(data, input.data() + offset, length);
    offset += length;
    return 0;
}

int main() {
    TCP tcp;
    Connection connection(tcp, 1);
    const char header[] = "P2PFILESHARINGPROJ";
    input.assign(header, header + 18);
    input.resize(32, 0);
    input[30] = 3;
    input[31] = 234; // 1002
    assert(connection.handshake(1001, 1002) == 1002);
    assert(output.size() == 32 && output[30] == 3 && output[31] == 233);

    output.clear();
    Bitfield bits(9, false);
    bits.addPiece(0);
    bits.addPiece(8);
    connection.sendBitfield(bits);
    assert((output == std::vector<unsigned char>{0, 0, 0, 3, 5, 128, 128}));
    input = output;
    offset = 0;
    Message received = connection.receiveMessage();
    assert(received.type == MessageType::BITFIELD && received.payload == bits.toBytes());

    input = {0, 0, 0, 0};
    offset = 0;
    bool rejected = false;
    try { connection.receiveMessage(); } catch (const std::runtime_error&) { rejected = true; }
    assert(rejected);

    input.assign(header, header + 18);
    input.resize(32, 0);
    input[31] = 1;
    offset = 0;
    rejected = false;
    try { connection.handshake(1001, 1002); } catch (const std::runtime_error&) { rejected = true; }
    assert(rejected);
}
