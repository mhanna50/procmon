CC=gcc
CFLAGS=-Wall -Wextra -O2
TARGET=procmon
SRC=src/main.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC)

run: $(TARGET)
	./$(TARGET)

test: $(TARGET)
	sh tests/test_cli.sh

clean:
	rm -f $(TARGET)
