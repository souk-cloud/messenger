# 메신저 빌드: make (서버+CLI 클라이언트), make gui (GTK3 클라이언트), make test
CC      ?= gcc
CFLAGS  ?= -std=gnu11 -Wall -Wextra -O2 -g
LDLIBS_SRV = -lpthread -lcrypt

COMMON  = common/proto.c
SERVER  = server/server.c server/users.c server/rooms.c server/transfer.c
CORE    = client/client_core.c

all: server_bin cli_client

server_bin: $(SERVER) $(COMMON) server/server.h common/proto.h
	$(CC) $(CFLAGS) -o $@ $(SERVER) $(COMMON) $(LDLIBS_SRV)

cli_client: client/cli_client.c $(CORE) $(COMMON) client/client_core.h common/proto.h
	$(CC) $(CFLAGS) -o $@ client/cli_client.c $(CORE) $(COMMON)

# GUI 클라이언트: sudo apt install libgtk-3-dev 필요
gui: gui_client
gui_client: client/gui_client.c $(CORE) $(COMMON) client/client_core.h common/proto.h
	$(CC) $(CFLAGS) -o $@ client/gui_client.c $(CORE) $(COMMON) \
	    $$(pkg-config --cflags --libs gtk+-3.0) -lpthread

test: all
	bash tests/run_tests.sh

clean:
	rm -f server_bin cli_client gui_client

.PHONY: all gui test clean
