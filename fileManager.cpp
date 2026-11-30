//file handling, store complete and partial files
#include "fileManager.h"
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <stdexcept>

FileManager::FileManager(const CommonConfig& config,
	     const PeerInfo& self,
	     const std::string& workingDirectory){
	fileSize = config.fileSize;
	pieceSize = config.pieceSize;
	numPieces = config.numPieces;
	std::filesystem::path peerDir = std::filesystem::path(workingDirectory) /
		("peer_" + std::to_string(self.peerId));
	filePath = peerDir / config.fileName;

	if(self.hasFile) {
		//We have to make sure the seed file exists before opening it
		//a wrong or truncated test file is caught at startup instead of causing failures mid-transfer
		if(!std::filesystem::exists(filePath)) {
			throw std::runtime_error("No seed file with the name " + filePath.string() + " exists!");
		}
		if(std::filesystem::file_size(filePath) != fileSize) {
			throw std::runtime_error("Seed file " + filePath.string() + " does not match FileSize in Common.cfg");
		}
	} else {
		//makes sure peer_<id>/ folder exists, creates an empty file, then resizes it to the full file size, filling it with zeros.
		//pieces are written into their correct positions as they arrive, in any order, instead of the file having to grow in sequence.
		std::error_code errorCode;
		std::filesystem::create_directories(peerDir, errorCode);
		if(errorCode) {
			throw std::runtime_error("Failed to create directory " + peerDir.string() + ": " + errorCode.message());
		}
		{
			std::ofstream create(filePath, std::ios::binary | std::ios::trunc);
			if(!create) {
				throw std::runtime_error("Failed to create: " + filePath.string());
			}
		}
		std::filesystem::resize_file(filePath, fileSize, errorCode);
		if(errorCode) {
			throw std::runtime_error("Failed to size " + filePath.string() + ": " + errorCode.message());
		}
	}

	file.open(filePath, std::ios::in | std::ios::out | std::ios::binary);
	if(!file.is_open()) {
		throw std::runtime_error("Failed to open: " + filePath.string());
	}
}

std::size_t FileManager::pieceLength(int index) const {
	if (index < 0 || index >= numPieces) throw std::out_of_range("No piece at index");
	std::uint64_t offset = static_cast<std::uint64_t>(index) * pieceSize;
	return static_cast<std::size_t>(std::min<std::uint64_t>(pieceSize, fileSize - offset));
}

std::vector<std::uint8_t> FileManager::readPiece(int index){
	std::vector<std::uint8_t> pieceData(pieceLength(index));
	std::lock_guard<std::mutex> lock(fileMutex);
	file.clear(); //a past failure must not poison later reads
	file.seekg(static_cast<std::streamoff>(index) * pieceSize, std::ios::beg);
	if(!file) throw std::runtime_error("Failed to seek piece");
	file.read(reinterpret_cast<char*>(pieceData.data()),
		static_cast<std::streamsize>(pieceData.size()));
	if(!file) throw std::runtime_error("Failed to read piece");
	return pieceData;
}

void FileManager::writePiece(int index, const std::vector<std::uint8_t>& data){
	//checks that the piece is the right length ( last piece shorter than others) and that the index is valid
	if(data.size() != pieceLength(index)) {
		throw std::runtime_error("Piece " + std::to_string(index) + " has the wrong size");
	}
	//locks mutex so other threads can't touch the file at the same time
	std::lock_guard<std::mutex> lock(fileMutex);
	file.clear();
	file.seekp(static_cast<std::streamoff>(index) * pieceSize, std::ios::beg);
	if(!file) throw std::runtime_error("Failed to seek piece");
	file.write(reinterpret_cast<const char*>(data.data()),
		static_cast<std::streamsize>(data.size()));
	file.flush(); //so readPiece and the finished file both see the data
	if(!file) throw std::runtime_error("Failed to write piece");
}