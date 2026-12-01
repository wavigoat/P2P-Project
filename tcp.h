#ifndef TCP_H
#define TCP_H

#include <string>

class TCP{
private:

public:
	int createListener(int port);
	int acceptConnection(int listenerSocket);
	int connectToHost(const std::string& host, int port);
	int sendAll(int sock, const void* data, size_t length);
	int rcvAll(int sock, void* data, size_t length);
};

#endif