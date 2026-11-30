// interested/not interested
#include "bitfield.h"
#include <vector>
#include <algorithm>
#include <stdexcept>

Bitfield::Bitfield(int numPieces, bool hasFile){
	if (numPieces < 0) {
		throw std::invalid_argument("numPieces cannot be negative");
	}
	pieces = std::vector<bool>(numPieces, hasFile);
}

bool Bitfield::hasPiece(int index) const{
	std::lock_guard<std::mutex> lock(mutex_);
	checkIndex(index);
	if(pieces[index]) return true;	
	return false;
}

void Bitfield::setPiece(int index, bool value) {
	std::lock_guard<std::mutex> lock(mutex_);
	checkIndex(index);
	pieces[static_cast<size_t>(index)] = value;
}

void Bitfield::addPiece(int index){
	std::lock_guard<std::mutex> lock(mutex_);
	checkIndex(index);
	if (pieces[static_cast<size_t>(index)] == false) {
		pieces[static_cast<size_t>(index)] = true;
	}
}

int Bitfield::ownedCount() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return static_cast<int>(std::count(pieces.begin(), pieces.end(), true));
}

int Bitfield::pieceCount() const{
	std::lock_guard<std::mutex> lock(mutex_);
	return static_cast<int>(pieces.size());
}

bool Bitfield::isComplete() const{
	std::lock_guard<std::mutex> lock(mutex_);
	if (pieces.empty()) return false;
	bool complete = std::all_of(pieces.begin(), pieces.end(), [](bool p) {return p;});
	return complete;

}

std::vector<int> Bitfield::missingFrom(const Bitfield& peer) const {
	std::vector<bool> selfCopy;
	std::vector<bool> peerCopy;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		selfCopy = pieces;
	}
	{
		std::lock_guard<std::mutex> lock(peer.mutex_);
		peerCopy = peer.pieces;
	}
	if (selfCopy.size() != peerCopy.size()) {
		throw std::invalid_argument("Bitfield sizes do not match");
	}

	std::vector<int> missing;
	for (size_t i = 0; i < selfCopy.size(); ++i) {
		if (peerCopy[i] && !selfCopy[i]) {
			missing.push_back(static_cast<int>(i));
		}
	}
	return missing;
}

void Bitfield::checkIndex(int index) const {
	if (index < 0 || index >= static_cast<int>(pieces.size())) {
		throw std::out_of_range("Bitfield index out of range");
	}
}

std::vector<uint8_t> Bitfield::toBytes() const {
	std::lock_guard<std::mutex> lock(mutex_);
	size_t numPieces = pieces.size();
	std::vector<uint8_t> bytes((numPieces + 7) / 8, 0);
	for (size_t i = 0; i < numPieces; ++i) {
		if (pieces[i]) {
			bytes[i / 8] |= static_cast<uint8_t>(1u << (7 - (i % 8)));
		}
	}
	return bytes;
}

void Bitfield::fromBytes(const std::vector<uint8_t>& data) {
	std::lock_guard<std::mutex> lock(mutex_);
	size_t numPieces = pieces.size();
	size_t expectedBytes = (numPieces + 7) / 8;
	if (data.size() != expectedBytes) {
		throw std::invalid_argument("Bitfield byte size mismatch");
	}

	size_t rem = numPieces % 8;
	if (rem != 0 && !data.empty()) {
		uint8_t usedMask = static_cast<uint8_t>(~((1u << (8 - rem)) - 1u));
		if ((data.back() & ~usedMask) != 0) {
			throw std::runtime_error("Non-zero spare bits in bitfield");
		}
	}

	for (size_t i = 0; i < numPieces; ++i) {
		pieces[i] = ((data[i / 8] >> (7 - (i % 8))) & 0x01u) != 0;
	}
}
