CC = gcc
CFLAGS = -Wall -Wextra -O2

# Executables
NS = nameserver
SS = storage_server
CL = client

all: $(NS) $(SS) $(CL)

$(NS): nm.c
	$(CC) $(CFLAGS) -o $(NS) nm.c

$(SS): ss.c
	$(CC) $(CFLAGS) -o $(SS) ss.c

$(CL): client.c
	$(CC) $(CFLAGS) -o $(CL) client.c

clean:
	rm -f $(NS) $(SS) $(CL)
