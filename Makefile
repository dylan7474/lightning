CC      := gcc
CFLAGS  := -Wall -Wextra -std=c11 -g $(shell pkg-config --cflags libwebsockets json-c ncurses libcurl libpng)
LDLIBS  := $(shell pkg-config --libs libwebsockets json-c ncurses libcurl libpng) -lm
TARGET  := lightning
SRC     := lightning.c

.PHONY: all clean run

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)
