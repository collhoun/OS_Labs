CC = gcc
CFLAGS = -O2 -Wall -Wextra -std=gnu11
LDLIBS = -lzmq

.PHONY: all clean
all: controller worker

controller: controller.o ipc.o
worker: worker.o ipc.o
controller.o worker.o ipc.o: ipc.h

clean:
	rm -f controller worker *.o