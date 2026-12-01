// the main program, handles choking and unchoking
#include "bitfield.h"
#include "config.h"
#include "connection.h"
#include "fileManager.h"
#include "logging.h"
#include "messages.h"
#include "sharedHeaders.h"
#include "tcp.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>
#include <unistd.h>
#include <algorithm>
#include <random>
#include <condition_variable>

// Toggles verbose console debug output across threads; disable for clean runs/demos.
static constexpr bool DEBUG_LOGS = false;

// Bundles everything owned for a single connected neighbor peer so its socket, framing connection, and protocol state stay together throughout the session.
struct PeerSession {
	int peerId = -1;
	int socketFd = -1;
	bool incoming = false;
	std::unique_ptr<Connection> connection;
	std::unique_ptr<NeighborState> state;
};

/**
 Lock acquisition order to prevent deadlocks:
1. pieceMutex - serializes piece updates/announcements and initial bitfield registration
2. chokingMutex - protects preferredNeighbors and optimisticNeighbor
3. neighborsMutex - protects active sessions list and connected peer IDs
4. requestedPiecesMutex - protects shared set of in-flight requested piece indices
Always acquire in this exact order (pieceMutex -> chokingMutex -> neighborsMutex -> requestedPiecesMutex), never the reverse.
(Note: pieceMutex may be held during blocking sends; timer threads acquire chokingMutex before neighborsMutex.)
*/

// Holds process-wide configuration, local peer resources, atomic coordination flags, and mutex-protected collections shared across worker threads.
struct SharedPeerState {
	CommonConfig config{};
	Bitfield ownBitfield;
	FileManager fileManager;
	Logger logger;
	std::atomic<bool> shuttingDown{false};
	std::atomic<bool> fileCompletionLogged{false};
	std::atomic<bool> completionAnnounced{false};
	// Serialize piece announcements and initial bitfields.
	std::mutex pieceMutex;

	std::mutex neighborsMutex;
	std::vector<std::unique_ptr<PeerSession>> neighbors;
	std::unordered_set<int> connectedPeerIds;

	std::mutex requestedPiecesMutex;
	std::unordered_set<int> requestedPieces;

	std::mutex threadsMutex;
	std::vector<std::thread> workerThreads;

	std::mutex chokingMutex;
	std::unordered_set<int> preferredNeighbors;
	int optimisticNeighbor = -1;

	std::mutex shutdownMutex;
	std::condition_variable shutdownCondVar;

	// Initializes all long-lived peer subsystems from parsed configuration values.
	SharedPeerState(const CommonConfig& cfg,
	                const PeerInfo& self,
	                int peerId,
	                const std::string& workingDir)
		: config(cfg),
		  ownBitfield(cfg.numPieces, self.hasFile),
		  fileManager(cfg, self, workingDir),
		  logger(peerId),
		  completionAnnounced(self.hasFile) {}
};

// A previously observed complete peer remains complete after disconnecting.
static bool allPeersComplete(SharedPeerState& state, std::size_t neighborCount) {
	if (!state.completionAnnounced.load(std::memory_order_acquire)) {
		return false;
	}
	std::lock_guard<std::mutex> lock(state.neighborsMutex);
	if (state.neighbors.size() != neighborCount) {
		return false;
	}
	for (const auto& session : state.neighbors) {
		if (!session || !session->state || !session->state->bitfield ||
		    !session->state->bitfieldInitialized.load(std::memory_order_acquire) ||
		    !session->state->bitfield->isComplete()) {
			return false;
		}
	}
	return true;
}

// Prints expected command-line invocation when arguments are missing or invalid
static void printUsage() {
	std::cerr << "Usage: ./peerProcess <peerId>\n";
}

// Looks up a peer entry by ID in the loaded PeerInfo list, returning nullptr if absent
static const PeerInfo* findPeerInfo(int targetId, const std::vector<PeerInfo>& peers) {
	for (const auto& peer : peers) {
		if (peer.peerId == targetId) {
			return &peer;
		}
	}
	return nullptr;
}

// Checks whether remoteId appears after myId in PeerInfo.cfg order
// Peers listed after self are expected to initiate incoming connections to self
static bool isListedAfterSelf(int remoteId, int myId, const std::vector<PeerInfo>& peers) {
	int myIndex = -1;
	int remoteIndex = -1;
	for (int i = 0; i < static_cast<int>(peers.size()); ++i) {
		if (peers[i].peerId == myId) {
			myIndex = i;
		}
		if (peers[i].peerId == remoteId) {
			remoteIndex = i;
		}
	}
	return myIndex >= 0 && remoteIndex > myIndex;
}

// Appends a spawned thread to SharedPeerState::workerThreads under threadsMutex so every background thread can be joined during shutdown
static void addWorkerThread(SharedPeerState& state, std::thread&& worker) {
	std::lock_guard<std::mutex> lock(state.threadsMutex);
	state.workerThreads.push_back(std::move(worker));
}

// Drains and joins all tracked worker threads one at a time without holding threadsMutex while blocking in thread::join()
static void joinAllWorkerThreads(SharedPeerState& state) {
	while (true) {
		std::thread nextThread;
		{
			std::lock_guard<std::mutex> lock(state.threadsMutex);
			if (state.workerThreads.empty()) {
				break;
			}
			nextThread = std::move(state.workerThreads.back());
			state.workerThreads.pop_back();
		}
		if (nextThread.joinable()) {
			nextThread.join();
		}
	}
}

// Checks if choke state is equal to parameter state and if not sends a message and changes neighbor's
// choking status.
static void setChokingState(PeerSession& session, bool choke){
	const bool prevChoke = session.state->iAmChokingPeer.exchange(
		choke, std::memory_order_acq_rel);
	if(prevChoke == choke){
		return;
	}
	try{
		if(choke){
			session.connection->sendMessage(Message{MessageType::CHOKE, {}});
		} else {
			session.connection->sendMessage(Message{MessageType::UNCHOKE, {}});
		}
	} catch(const std::exception&){
		session.state->iAmChokingPeer.store(prevChoke, std::memory_order_release);
	}
}

// Applies choking selections on neighbors
static void updateChokingStates(SharedPeerState& state){
	std::vector<PeerSession*> activeSessions;
	{
		std::lock_guard<std::mutex> lock(state.neighborsMutex);
		for(const auto& session : state.neighbors){
			if(session && session->socketFd >= 0){
      				activeSessions.push_back(session.get());
			}
		}
	}
	for(PeerSession* session : activeSessions){
		bool isPreferred = state.preferredNeighbors.count(session->peerId) > 0;
		bool isOptimistic = state.optimisticNeighbor == session->peerId;
		bool toUnchoke = isPreferred || isOptimistic;
		setChokingState(*session, !toUnchoke);

	}
}

static void selectPreferredNeighbors(SharedPeerState& state){
	thread_local std::mt19937 generator{std::random_device{}()};
	std::lock_guard<std::mutex> lock(state.chokingMutex);
	std::vector<std::pair<int, long>> candidates;
	{
		std::lock_guard<std::mutex> neighborLock(state.neighborsMutex);
		for(const auto& session : state.neighbors){
			if(!session || session->socketFd < 0){
				continue;
			}
			long bytesReceived = session->state->bytesReceivedInterval.exchange(0);
			if(session->state->peerInterestedInMe.load()){
				candidates.emplace_back(session->peerId, bytesReceived);
				
			}
		}
	}

	std::shuffle(candidates.begin(), candidates.end(), generator);	
	if(!state.ownBitfield.isComplete()){
		std::stable_sort(candidates.begin(), 
		   	candidates.end(), 
		   	[](const auto& a, const auto& b){
				return a.second > b.second;
		   	}
		);
	}
	auto previousPreferredNeighbors = state.preferredNeighbors;
	state.preferredNeighbors.clear();

	int neighborSelectionCount = std::min(state.config.numberOfPreferredNeighbors, 
				       static_cast<int>(candidates.size()));
	for(int i = 0; i < neighborSelectionCount; i++){
		state.preferredNeighbors.insert(candidates[i].first);
	}
	if(previousPreferredNeighbors != state.preferredNeighbors){
		std::vector<int> neighborIds(state.preferredNeighbors.begin(), state.preferredNeighbors.end());
		state.logger.preferredNeighborsChanged(neighborIds);
	}
	updateChokingStates(state);
}

static void selectOptimisticNeighbor(SharedPeerState& state){
	thread_local std::mt19937 generator{std::random_device{}()};
	std::lock_guard<std::mutex> lock(state.chokingMutex);
	std::vector<int> candidates;
	bool previousOptimisticStillEligible = false;
	
	{
		std::lock_guard<std::mutex> neighborLock(state.neighborsMutex);
		for(const auto& session : state.neighbors){
			if(!session || session->socketFd < 0){
				continue;
			}
			if(session->state->peerInterestedInMe.load() && session->state->iAmChokingPeer.load()){
				candidates.emplace_back(session->peerId);
			}
			if(session->peerId == state.optimisticNeighbor && session->state->peerInterestedInMe.load()){
				previousOptimisticStillEligible = true;
			}
		}
	}
	int previousOptimisticNeighbor = state.optimisticNeighbor;
	if(candidates.size() > 0){
		std::uniform_int_distribution<std::size_t> dist(0, candidates.size() - 1);
		int candidate = candidates[dist(generator)];
		state.optimisticNeighbor = candidate;
	} else if(!previousOptimisticStillEligible){
		state.optimisticNeighbor = -1;
	}
	updateChokingStates(state);

	if(previousOptimisticNeighbor != state.optimisticNeighbor &&
		state.optimisticNeighbor != -1){
		state.logger.optimisticUnchokedChanged(state.optimisticNeighbor);
	}
}

static void runPreferredNeighborLoop(SharedPeerState& state){
	const auto interval = std::chrono::seconds(state.config.unchokingInterval);	
	std::unique_lock<std::mutex> lock(state.shutdownMutex);
	while(!state.shuttingDown.load()){
		bool shouldShutdown = state.shutdownCondVar.wait_for(lock, interval, 
		[&state](){return state.shuttingDown.load();});
		if(shouldShutdown){
			break;
		}
		lock.unlock();
		try {
			selectPreferredNeighbors(state);
		} catch (...) {
		}
		lock.lock();
	}
}

static void runOptimisticNeighborLoop(SharedPeerState& state){
	const auto interval = std::chrono::seconds(state.config.optimisticUnchokingInterval);	
	std::unique_lock<std::mutex> lock(state.shutdownMutex);
	while(!state.shuttingDown.load()){
		bool shouldShutdown = state.shutdownCondVar.wait_for(lock, interval, 
		[&state](){return state.shuttingDown.load();});
		if(shouldShutdown){
			break;
		}
		lock.unlock();
		try {
			selectOptimisticNeighbor(state);
		} catch (...) {
		}
		lock.lock();
	}
}

// Selects a random missing piece from this neighbor that is not already in requestedPieces.
// Returns -1 if no piece can be requested.
static int selectPieceToRequest(SharedPeerState& state, NeighborState& neighborState) {
	thread_local std::mt19937 generator{std::random_device{}()};
	if (!neighborState.bitfield) {
		return -1;
	}

	std::vector<int> candidates = state.ownBitfield.missingFrom(*neighborState.bitfield);
	if (candidates.empty()) {
		return -1;
	}

	{
		std::lock_guard<std::mutex> lock(state.requestedPiecesMutex);
		candidates.erase(
			std::remove_if(candidates.begin(),
			               candidates.end(),
			               [&](int pieceIdx) {
				               return state.requestedPieces.find(pieceIdx) !=
				                      state.requestedPieces.end();
			               }),
			candidates.end());
	}

	if (candidates.empty()) {
		return -1;
	}

	std::uniform_int_distribution<std::size_t> dist(0, candidates.size() - 1);
	return candidates[dist(generator)];
}

// Compares what pieces we lack against what this neighbor has and sends INTERESTED or NOT_INTERESTED
// When forceSend is true, always sends the current answer, otherwise sends only when interest state changes
static void syncInterestWithNeighbor(SharedPeerState& state,
                                     Connection& conn,
                                     NeighborState& neighborState,
                                     bool forceSend = false) {
	if (!neighborState.bitfield) {
		return;
	}

	const std::vector<int> missing = state.ownBitfield.missingFrom(*neighborState.bitfield);
	const bool wantPieces = !missing.empty();
	const bool previousInterest = neighborState.iAmInterestedInPeer.exchange(
		wantPieces, std::memory_order_acq_rel);

	if (forceSend || wantPieces != previousInterest) {
		if (wantPieces) {
			conn.sendMessage(Message{MessageType::INTERESTED, {}});
		} else {
			conn.sendMessage(Message{MessageType::NOT_INTERESTED, {}});
		}
	}
}

// Sends a REQUEST for a newly chosen unrequested piece if we do not already have an
// outstanding request on this neighbor connection.
static void sendNextRequestIfPossible(SharedPeerState& state,
                                      Connection& conn,
                                      NeighborState& neighborState) {
	if (neighborState.outstandingRequestPiece >= 0) {
		return;
	}
	while (true) {
		const int pieceIdx = selectPieceToRequest(state, neighborState);
		if (pieceIdx < 0) {
			return;
		}
		bool inserted = false;
		{
			std::lock_guard<std::mutex> lock(state.requestedPiecesMutex);
			inserted = state.requestedPieces.insert(pieceIdx).second;
		}
		if (inserted) {
			neighborState.outstandingRequestPiece = pieceIdx;
			conn.sendMessage(
				makeIndexMessage(MessageType::REQUEST, static_cast<std::uint32_t>(pieceIdx)));
			return;
		}
	}
}

// Dispatches a single decoded protocol message from remoteId, updating neighbor state, writing to the peer log, and reacting to bitfield/piece availability
static void handleIncomingMessage(SharedPeerState& state,
                                  Connection& conn,
                                  NeighborState& neighborState,
                                  int remoteId,
                                  const Message& msg) {
	switch (msg.type) {
		case MessageType::CHOKE:
			// Neighbor choked us, record in log and atomic state flag
			state.logger.chokedBy(remoteId);
			neighborState.peerChokingMe.store(true, std::memory_order_release);
			if (neighborState.outstandingRequestPiece >= 0) {
				const int pieceToClear = neighborState.outstandingRequestPiece;
				{
					std::lock_guard<std::mutex> lock(state.requestedPiecesMutex);
					state.requestedPieces.erase(pieceToClear);
				}
				neighborState.outstandingRequestPiece = -1;
			}
			if (DEBUG_LOGS) {
				std::cout << "[Peer " << remoteId << "] sent CHOKE\n";
			}
			break;

		case MessageType::UNCHOKE:
			// Neighbor unchoked us, record in log and clear choking flag
			state.logger.unchokedBy(remoteId);
			neighborState.peerChokingMe.store(false, std::memory_order_release);
			sendNextRequestIfPossible(state, conn, neighborState);
			if (DEBUG_LOGS) {
				std::cout << "[Peer " << remoteId << "] sent UNCHOKE\n";
			}
			break;

		case MessageType::INTERESTED:
			// Neighbor wants pieces we have, mark them as interested for choking decisions.
			state.logger.receivedInterested(remoteId);
			neighborState.peerInterestedInMe.store(true, std::memory_order_release);
			if (DEBUG_LOGS) {
				std::cout << "[Peer " << remoteId << "] sent INTERESTED\n";
			}
			break;

		case MessageType::NOT_INTERESTED:
			// Neighbor does not want pieces from us right now
			state.logger.receivedNotInterested(remoteId);
			neighborState.peerInterestedInMe.store(false, std::memory_order_release);
			if (DEBUG_LOGS) {
				std::cout << "[Peer " << remoteId << "] sent NOT_INTERESTED\n";
			}
			break;

		case MessageType::HAVE: {
			// Neighbor acquired a piece, log it, update their bitfield, and re-evaluate interest if this gives us something we are missing
			const std::uint32_t pieceIdx = readPieceIndex(msg);
			state.logger.receivedHave(remoteId, static_cast<int>(pieceIdx));
			if (neighborState.bitfield) {
				neighborState.bitfield->addPiece(static_cast<int>(pieceIdx));
			}
			neighborState.bitfieldInitialized.store(true, std::memory_order_release);
			syncInterestWithNeighbor(state, conn, neighborState, false);
			if (!neighborState.peerChokingMe.load(std::memory_order_acquire)) {
				sendNextRequestIfPossible(state, conn, neighborState);
			}
			if (DEBUG_LOGS) {
				std::cout << "[Peer " << remoteId << "] sent HAVE piece " << pieceIdx << "\n";
			}
			break;
		}

		case MessageType::BITFIELD: {
			// Decode neighbor's bitfield payload (throwing on malformed data), mark it initialized, and always reply with INTERESTED or NOT_INTERESTED
			try {
				if (neighborState.bitfield) {
					neighborState.bitfield->fromBytes(msg.payload);
				}
				neighborState.bitfieldInitialized.store(true, std::memory_order_release);
				syncInterestWithNeighbor(state, conn, neighborState, true);
				if (DEBUG_LOGS) {
					std::cout << "[Peer " << remoteId << "] sent BITFIELD ("
					          << msg.payload.size() << " bytes)\n";
				}
			} catch (const std::exception& ex) {
				throw std::runtime_error(
					"Invalid BITFIELD from peer " + std::to_string(remoteId) + ": " + ex.what());
			}
			break;
		}

		case MessageType::REQUEST: {
			const std::uint32_t pieceIdx = readPieceIndex(msg);
			if (neighborState.iAmChokingPeer.load(std::memory_order_acquire)) {
				if (DEBUG_LOGS) {
					std::cout << "[Peer " << remoteId << "] ignored REQUEST piece " << pieceIdx
					          << " while choked\n";
				}
				break;
			}

			const std::vector<std::uint8_t> pieceData =
				state.fileManager.readPiece(static_cast<int>(pieceIdx));
			conn.sendMessage(makePieceMessage(pieceIdx, pieceData));
			if (DEBUG_LOGS) {
				std::cout << "[Peer " << remoteId << "] sent PIECE " << pieceIdx
				          << " (" << pieceData.size() << " bytes)\n";
			}
			break;
		}

		case MessageType::PIECE: {
			// Finish announcing each piece before another can complete the file.
			std::lock_guard<std::mutex> pieceLock(state.pieceMutex);
			const std::uint32_t pieceIdx = readPieceIndex(msg);
			const int pieceIndexSigned = static_cast<int>(pieceIdx);
			if (state.ownBitfield.hasPiece(pieceIndexSigned)) {
				if (neighborState.outstandingRequestPiece == pieceIndexSigned) {
					neighborState.outstandingRequestPiece = -1;
				}
				if (!neighborState.peerChokingMe.load(std::memory_order_acquire)) {
					sendNextRequestIfPossible(state, conn, neighborState);
				}
				break;
			}
			const std::vector<std::uint8_t> pieceData = readPieceData(msg);

			// Write piece to disk.
			state.fileManager.writePiece(pieceIndexSigned, pieceData);

			// Record piece in our own bitfield.
			state.ownBitfield.addPiece(pieceIndexSigned);

			// Add piece byte count to neighbor's bytesReceivedInterval.
			neighborState.bytesReceivedInterval.fetch_add(
				static_cast<long>(pieceData.size()), std::memory_order_relaxed);

			// Log downloadedPiece using ownedCount() for the piece count.
			state.logger.downloadedPiece(
				remoteId, pieceIndexSigned, static_cast<int>(state.ownBitfield.ownedCount()));

			// Remove piece from requested set and clear outstanding request if matching.
			{
				std::lock_guard<std::mutex> lock(state.requestedPiecesMutex);
				state.requestedPieces.erase(pieceIndexSigned);
			}
			if (neighborState.outstandingRequestPiece == pieceIndexSigned) {
				neighborState.outstandingRequestPiece = -1;
			}

			// Copy neighbor list under its lock, release it, then send HAVE to everyone.
			struct NeighborTarget {
				Connection* connection;
				NeighborState* state;
				int socketFd;
			};
			std::vector<NeighborTarget> targets;
			{
				std::lock_guard<std::mutex> lock(state.neighborsMutex);
				targets.reserve(state.neighbors.size());
				for (const auto& session : state.neighbors) {
					if (session && session->socketFd >= 0 && session->connection && session->state) {
						targets.push_back(NeighborTarget{
							session->connection.get(), session->state.get(), session->socketFd});
					}
				}
			}

			const Message haveMsg = makeIndexMessage(MessageType::HAVE, pieceIdx);
			for (const auto& target : targets) {
				try {
					target.connection->sendMessage(haveMsg);
				} catch (const std::exception&) {
				}
			}

			// Re-check interest for every neighbor and send NOT_INTERESTED where needed.
			for (const auto& target : targets) {
				try {
					syncInterestWithNeighbor(state, *target.connection, *target.state, false);
				} catch (const std::exception&) {
				}
			}

			// If ownBitfield is complete, log completeFile once.
			if (state.ownBitfield.isComplete() &&
			    !state.fileCompletionLogged.exchange(true, std::memory_order_acq_rel)) {
				state.logger.completeFile();
				state.completionAnnounced.store(true, std::memory_order_release);
			}

			// If still unchoked by this neighbor, send the next REQUEST.
			if (!neighborState.peerChokingMe.load(std::memory_order_acquire)) {
				sendNextRequestIfPossible(state, conn, neighborState);
			}

			if (DEBUG_LOGS) {
				std::cout << "[Peer " << remoteId << "] received PIECE " << pieceIdx
				          << " (" << pieceData.size() << " bytes)\n";
			}
			break;
		}
	}
}

// Continuously reads framed messages from a single neighbor until shutdown is requested or a socket/protocol error ends the stream
static void runReceiveLoop(SharedPeerState& state,
                           Connection& conn,
                           NeighborState& neighborState,
                           int remoteId) {
	while (!state.shuttingDown.load(std::memory_order_acquire)) {
		try {
			Message msg = conn.receiveMessage();
			if (state.shuttingDown.load(std::memory_order_acquire)) {
				break;
			}
			handleIncomingMessage(state, conn, neighborState, remoteId, msg);
		} catch (const std::exception& ex) {
			// A closed socket or shutdown() wakeup throws here, exit quietly if shutting down
			if (state.shuttingDown.load(std::memory_order_acquire)) {
				break;
			}
			const bool neighborAlreadyComplete =
				neighborState.bitfield &&
				neighborState.bitfieldInitialized.load(std::memory_order_acquire) &&
				neighborState.bitfield->isComplete();
			if (!neighborAlreadyComplete) {
				std::cerr << "Receive loop ended for peer " << remoteId
				          << ": " << ex.what() << "\n";
			}
			break;
		}
	}
}

/**
Runs on a dedicated thread per connection
Performs the handshake, validates incoming peer IDs, creates NeighborState and PeerSession
Registers neighbor under neighborsMutex, logs connection, sends our bitfield, and enters runReceiveLoop
*/

static void handlePeerConnection(SharedPeerState& state,
                                 TCP& tcp,
                                 int myId,
                                 const std::vector<PeerInfo>& peers,
                                 int socketFd,
                                 bool incoming,
                                 int expectedPeerId) {
	PeerSession* registeredSession = nullptr;
	int negotiatedId = expectedPeerId;

	// Closes socket once without double-closing if it was already moved into PeerSession
	auto closeSocketIfOpen = [&]() {
		if (registeredSession != nullptr) {
			std::lock_guard<std::mutex> lock(state.neighborsMutex);
			if (registeredSession->socketFd >= 0) {
				close(registeredSession->socketFd);
				registeredSession->socketFd = -1;
			}
			socketFd = -1;
		} else if (socketFd >= 0) {
			close(socketFd);
			socketFd = -1;
		}
	};

	if (state.shuttingDown.load(std::memory_order_acquire)) {
		closeSocketIfOpen();
		return;
	}

	try {
		auto conn = std::make_unique<Connection>(tcp, socketFd);

		// For incoming connections, pass 0 to accept any peer ID in the handshake and verify ID exists in PeerInfo.cfg and is listed after self
		if (incoming) {
			negotiatedId = conn->handshake(myId, 0);
			if (findPeerInfo(negotiatedId, peers) == nullptr ||
			    !isListedAfterSelf(negotiatedId, myId, peers)) {
				throw std::runtime_error("Unexpected peer ID " + std::to_string(negotiatedId));
			}
		} else {
			negotiatedId = conn->handshake(myId, expectedPeerId);
		}

		auto neighborState = std::make_unique<NeighborState>(negotiatedId, state.config.numPieces);
		auto session = std::make_unique<PeerSession>();
		session->peerId = negotiatedId;
		session->socketFd = socketFd;
		session->incoming = incoming;
		session->connection = std::move(conn);
		session->state = std::move(neighborState);

		Connection* connPtr = session->connection.get();
		NeighborState* neighborStatePtr = session->state.get();

		// Send the initial bitfield before the session can receive HAVE messages.
		// The lock prevents a piece update between the snapshot and registration.
		std::unique_lock<std::mutex> pieceLock(state.pieceMutex);
		connPtr->sendBitfield(state.ownBitfield);

		// Atomically check shutdown/duplicate peer ID and register session
		// Unlock before calling shutdown() so blocking socket calls never run under lock
		{
			std::unique_lock<std::mutex> lock(state.neighborsMutex);
			if (state.shuttingDown.load(std::memory_order_acquire)) {
				const int fdToShutdown = session->socketFd;
				lock.unlock();
				if (fdToShutdown >= 0) {
					shutdown(fdToShutdown, SHUT_RDWR);
				}
				closeSocketIfOpen();
				return;
			}
			if (!state.connectedPeerIds.insert(negotiatedId).second) {
				const int fdToShutdown = session->socketFd;
				lock.unlock();
				if (fdToShutdown >= 0) {
					shutdown(fdToShutdown, SHUT_RDWR);
				}
				closeSocketIfOpen();
				return;
			}
			registeredSession = session.get();
			state.neighbors.push_back(std::move(session));
		}
		pieceLock.unlock();

		if (incoming) {
			state.logger.connectedFrom(negotiatedId);
		} else {
			state.logger.connectedTo(negotiatedId);
		}

		// Enter blocking message receive loop for peer
		runReceiveLoop(state, *connPtr, *neighborStatePtr, negotiatedId);
	} catch (const std::exception& ex) {
		if (!state.shuttingDown.load(std::memory_order_acquire)) {
			std::cerr << "Connection error for peer " << negotiatedId << ": "
			          << ex.what() << "\n";
		}
		closeSocketIfOpen();
	}
}

// Accepts incomingCount client connections on listenerSocket
// Spawns a dedicated thread per connection so slow or silent peer cannot block accept()
static void runAcceptLoop(SharedPeerState& state,
                          TCP& tcp,
                          int listenerSocket,
                          int myId,
                          const std::vector<PeerInfo>& peers,
                          int incomingCount) {
	for (int accepted = 0; accepted < incomingCount; ++accepted) {
		if (state.shuttingDown.load(std::memory_order_acquire)) {
			break;
		}
		const int clientSocket = tcp.acceptConnection(listenerSocket);
		if (clientSocket < 0) {
			if (!state.shuttingDown.load(std::memory_order_acquire)) {
				std::cerr << "acceptConnection failed\n";
			}
			break;
		}

		addWorkerThread(
			state,
			std::thread([&state, &tcp, myId, &peers, clientSocket]() {
				handlePeerConnection(state, tcp, myId, peers, clientSocket, true, 0);
			}));
	}

}

// Connects out to each predecessor peer in order
// Retries if earlier peer has not opened its listening socket yet, spawns a thread per socket
static void runOutgoingConnections(SharedPeerState& state,
                                 TCP& tcp,
                                 int myId,
                                 const std::vector<PeerInfo>& peers,
                                 const std::vector<int>& predecessors) {
	constexpr auto retryDelay = std::chrono::milliseconds(200);

	for (int predId : predecessors) {
		if (state.shuttingDown.load(std::memory_order_acquire)) {
			break;
		}

		const PeerInfo* predInfo = findPeerInfo(predId, peers);
		if (predInfo == nullptr) {
			std::cerr << "Missing PeerInfo for predecessor " << predId << "\n";
			continue;
		}

		int sock = -1;
		while (!state.shuttingDown.load(std::memory_order_acquire)) {
			sock = tcp.connectToHost(predInfo->hostName, predInfo->port);
			if (sock >= 0) {
				break;
			}
			std::this_thread::sleep_for(retryDelay);
		}

		if (sock < 0) {
			continue;
		}

		addWorkerThread(
			state,
			std::thread([&state, &tcp, myId, &peers, sock, predId]() {
				handlePeerConnection(state, tcp, myId, peers, sock, false, predId);
			}));
	}
}

// Parses CLI arguments, loads configuration, initializes SharedPeerState,
// starts listener/outgoing connection threads, and performs ordered socket shutdown and joins
int main(int argc, char* argv[]) {
	// Validate CLI argument count, parse positive integer peerId, and ignore SIGPIPE
	if (argc != 2) {
		printUsage();
		return 1;
	}

	int myId = 0;
	try {
		std::size_t parsedLen = 0;
		myId = std::stoi(argv[1], &parsedLen);
		if (parsedLen != std::string(argv[1]).size() || myId <= 0) {
			std::cerr << "Error: peerId must be a positive integer.\n";
			return 1;
		}
	} catch (const std::exception& ex) {
		std::cerr << "Error parsing peerId: " << ex.what() << "\n";
		return 1;
	}

	std::signal(SIGPIPE, SIG_IGN);

	// Load Common.cfg and PeerInfo.cfg, resolve self and predecessors, compute how many incoming connections peer should accept
	CommonConfig config{};
	std::vector<PeerInfo> peers;
	PeerInfo self{};
	std::vector<int> predecessors;
	int incomingCount = 0;

	try {
		config = Config::loadCommonConfig();
		peers = Config::loadPeerInfo();
		self = Config::getPeerInfo(myId, peers);
		const std::vector<PeerInfo> predInfos = Config::getPredecessors(myId, peers);
		predecessors.reserve(predInfos.size());
		for (const auto& p : predInfos) {
			predecessors.push_back(p.peerId);
		}

		const int totalPeers = static_cast<int>(peers.size());
		const int predCount = static_cast<int>(predecessors.size());
		incomingCount = totalPeers - 1 - predCount;
		if (incomingCount < 0) {
			throw std::runtime_error("Negative incoming connection count");
		}
	} catch (const std::exception& ex) {
		std::cerr << "Config error: " << ex.what() << "\n";
		return 1;
	}

	// Construct SharedPeerState (Logger, own Bitfield, FileManager, locks)
	std::unique_ptr<SharedPeerState> state;
	try {
		state = std::make_unique<SharedPeerState>(config, self, myId, ".");
	} catch (const std::exception& ex) {
		std::cerr << "Initialization error: " << ex.what() << "\n";
		return 1;
	}

	if (DEBUG_LOGS) {
		std::cout << "Peer " << myId
		          << " - predecessors: " << predecessors.size()
		          << ", incoming: " << incomingCount << "\n";
	}

	// Open listening socket only if this peer expects incoming connections
	TCP tcp;
	int listenerSocket = -1;
	if (incomingCount > 0) {
		listenerSocket = tcp.createListener(self.port);
		if (listenerSocket < 0) {
			std::cerr << "Failed to create listener on port " << self.port << "\n";
			return 1;
		}
	}

	// Launch accept and outgoing connection threads and track them in SharedPeerState
	if (listenerSocket >= 0) {
		addWorkerThread(
			*state,
			std::thread([&state, &tcp, listenerSocket, myId, &peers, incomingCount]() {
				runAcceptLoop(*state, tcp, listenerSocket, myId, peers, incomingCount);
			}));
	}

	if (!predecessors.empty()) {
		addWorkerThread(
			*state,
			std::thread([&state, &tcp, myId, &peers, predecessors]() {
				runOutgoingConnections(*state, tcp, myId, peers, predecessors);
			}));
	}

	addWorkerThread(
		*state, 
		std::thread([&state]() {
			runPreferredNeighborLoop(*state);
		}));

	addWorkerThread(
		*state, 
		std::thread([&state]() {
			runOptimisticNeighborLoop(*state);
		}));


	// Keep serving until the local file and every configured peer are complete.
	while (!allPeersComplete(*state, peers.size() - 1)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	// Brief grace period so in-flight HAVE/completion messages can drain before shutdown.
	std::this_thread::sleep_for(std::chrono::seconds(2));

	{
		std::lock_guard<std::mutex> lock(state->shutdownMutex);
		state->shuttingDown.store(true, std::memory_order_release);
	}
	state->shutdownCondVar.notify_all();

	// Unblock any thread stuck in accept() before joining worker threads
	if (listenerSocket >= 0) {
		shutdown(listenerSocket, SHUT_RDWR);
	}

	// Unblock any receive threads stuck in recv() across active peer sockets
	{
		std::lock_guard<std::mutex> lock(state->neighborsMutex);
		for (const auto& session : state->neighbors) {
			if (session && session->socketFd >= 0) {
				shutdown(session->socketFd, SHUT_RDWR);
			}
		}
	}

	// Wait for all accept, outgoing-connect, and per-connection threads to finish
	joinAllWorkerThreads(*state);
	if (listenerSocket >= 0) {
		close(listenerSocket);
	}

	// Close remaining open peer socket descriptors after all threads have exited
	{
		std::lock_guard<std::mutex> lock(state->neighborsMutex);
		for (const auto& session : state->neighbors) {
			if (session && session->socketFd >= 0) {
				close(session->socketFd);
				session->socketFd = -1;
			}
		}
	}

	return 0;
}
