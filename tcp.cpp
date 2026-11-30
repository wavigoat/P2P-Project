// handling tcp connection between peers
#include "tcp.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cerrno>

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
