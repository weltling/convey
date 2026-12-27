CXXFLAGS ?= -O2 -Wall -Wextra
VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null || sed -n 's/^VERSION=//p' Makefile)
SRC = src/main.cxx src/posix.cxx src/linux_baud.cxx

ifeq ($(STATIC),1)
LDFLAGS += -static
endif

.PHONY: all test clean

all: convey

convey: $(SRC) src/cli.h src/console.h src/session.h src/endpoint.h src/posix_serial.h src/CLI11.hpp GNUmakefile Makefile
	$(CXX) $(CPPFLAGS) -I. -Isrc $(CXXFLAGS) -std=c++17 -DCONVEY_VERSION='"$(VERSION)"' $(LDFLAGS) -o $@ $(SRC) $(LDLIBS)

test: convey
	python3 test/linux_integration.py ./convey

clean:
	rm -f convey
