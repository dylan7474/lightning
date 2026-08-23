CC      := gcc
CFLAGS  := -Wall -Wextra -std=c11 -g $(shell pkg-config --cflags libwebsockets json-c ncurses libcurl libpng) -Ivendor/civetweb
LDLIBS  := $(shell pkg-config --libs libwebsockets json-c ncurses libcurl libpng) -lm -lpthread
TARGET  := lightning
SRC     := lightning.c

# Vendored embeddable HTTP server for `--serve` (see vendor/civetweb/LICENSE.md).
# Not on pkg-config on every distro this needs to build on, so it's vendored
# source rather than a system dependency. NO_SSL/NO_CGI: the local web UI is
# plain HTTP (TLS to Blitzortung is handled separately by libwebsockets) and
# doesn't need civetweb's CGI support, so both are trimmed from the build.
CIVETWEB_SRC   := vendor/civetweb/civetweb.c
CIVETWEB_OBJ   := vendor/civetweb/civetweb.o
CIVETWEB_FLAGS := -Wall -std=c11 -O2 -DNO_SSL -DNO_CGI -Ivendor/civetweb

.PHONY: all clean run serve

all: $(TARGET)

$(CIVETWEB_OBJ): $(CIVETWEB_SRC)
	$(CC) $(CIVETWEB_FLAGS) -c -o $@ $<

$(TARGET): $(SRC) $(CIVETWEB_OBJ)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(CIVETWEB_OBJ) $(LDLIBS)

run: $(TARGET)
	./$(TARGET)

serve: $(TARGET)
	./$(TARGET) --serve

clean:
	rm -f $(TARGET) $(CIVETWEB_OBJ)
