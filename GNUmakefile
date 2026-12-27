CXXFLAGS ?= -O2 -Wall -Wextra
include version.mk
GIT_VERSION := $(shell git describe --tags --always --dirty 2>/dev/null)
ifneq ($(GIT_VERSION),)
VERSION := $(GIT_VERSION)
endif
SRC = src/main.cxx src/posix.cxx src/linux_baud.cxx

ifeq ($(STATIC),1)
LDFLAGS += -static
endif

.PHONY: all test clean FORCE

all: convey

convey: $(SRC) src/cli.h src/console.h src/session.h src/endpoint.h src/posix_serial.h src/CLI11.hpp GNUmakefile config.h
	$(CXX) $(CPPFLAGS) -I. -Isrc $(CXXFLAGS) -std=c++17 $(LDFLAGS) -o $@ $(SRC) $(LDLIBS)

config.h: version.mk FORCE
	@printf '%s\n' '#define VERSION "$(VERSION)"' >$@

FORCE:

test: convey
	python3 test/linux_integration.py ./convey

clean:
	rm -f convey config.h
