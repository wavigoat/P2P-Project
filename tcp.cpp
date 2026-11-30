// handling tcp connection between peers
#include "tcp.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cerrno>
#include <string>

int TCP::createListener(int port){
	int listenerSocket = socket(AF_INET, SOCK_STREAM, 0);
	
	if(listenerSocket == -1){
		return -1;
	}

	int one = 1;
	if(setsockopt(listenerSocket, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0){
		close(listenerSocket);
		return -1;
	}
	

	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(port);
	address.sin_addr.s_addr = htonl(INADDR_ANY);

	if(bind(listenerSocket, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0){
		close(listenerSocket);
		return -1;
	}
	
	if(listen(listenerSocket, SOMAXCONN) != 0){
		close(listenerSocket);
		return -1;
	}
	return  listenerSocket;
}

int TCP::acceptConnection(int listenerSocket){
	while(true){
		int peerSocket = accept(listenerSocket, nullptr, nullptr);
		if(peerSocket != -1){
			return peerSocket;
		}
		if (errno != EINTR){
			return -1;
		}
	}
}

int TCP::connectToHost(const std::string& host, int port){
	addrinfo hints{};
	addrinfo* results = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;
	std::string portString = std::to_string(port);

	int candidateStatus = getaddrinfo(host.c_str(), portString.c_str(), &hints, &results);
	if(candidateStatus != 0){
		return -1;
	}
	
	for(addrinfo* current = results; current != nullptr; current = current->ai_next){
		int sock = socket(current->ai_family, current->ai_socktype, current->ai_protocol);
		if(sock == -1) continue;
		int connection = connect(sock, current->ai_addr, current->ai_addrlen);
		if(connection == 0){
			freeaddrinfo(results);
			return sock;
		} else {
			close(sock);
		}
	}
	freeaddrinfo(results);
	return -1;
}

int TCP::sendAll(int sock, const void* data, size_t length){
	size_t totalSent = 0;
	const char* buffer = static_cast<const char*>(data);
	while(totalSent < length){
		ssize_t sentLength = send(sock, buffer + totalSent, length - totalSent, 0);
		if(sentLength != -1){
			totalSent += sentLength;
		} else if(sentLength == -1 && errno == EINTR) {
			continue;
		} else {
			return -1;
		}
	}
	return 0;
}

int TCP::rcvAll(int sock, void* data, size_t length){
	size_t totalReceived = 0;
	char* buffer = static_cast<char*> (data);
	while(totalReceived < length){
		ssize_t receivedLength = recv(sock, buffer + totalReceived, length - totalReceived, 0);
		if(receivedLength > 0){
			totalReceived += receivedLength;
		} else if(receivedLength == -1 && errno == EINTR){
			continue;
		} else {
			return -1;
		}
	}
	return 0;
}
