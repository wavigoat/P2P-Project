class TCP{
private:

public:
	int createListener(int port);
	int acceptConnection(int listenerSocket);
};
