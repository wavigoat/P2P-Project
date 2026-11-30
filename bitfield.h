#ifndef BITFIELD_H
#define BITFIELD_H

#include <vector>
#include <cstdint>
#include <mutex>

class Bitfield {
private:
	std::vector<bool> pieces;
	mutable std::mutex mutex_;
	void checkIndex(int index) const;

public:
	Bitfield(int numPieces, bool hasFile);

	Bitfield(const Bitfield&) = delete;
    Bitfield& operator=(const Bitfield&) = delete;

	// Bounds-checked piece access and mutation
	bool hasPiece(int index) const;
	void setPiece(int index, bool value = true);
	void addPiece(int index);

	// Total pieces in file vs. pieces currently owned
	int pieceCount() const;
	int ownedCount() const;
	bool isComplete() const;

	// Returns piece indices that `peer` has and this bitfield lacks
    std::vector<int> missingFrom(const Bitfield& peer) const;

    // Packed-bit wire serialization / deserialization (MSB-first per byte, spare bits 0)
    std::vector<uint8_t> toBytes() const;
    void fromBytes(const std::vector<uint8_t>& data);
};

#endif
