CXXFLAGS ?= -O2 -Wall -Wextra
SANITIZER_CXXFLAGS = -Og -g -Wall -Wextra -fno-omit-frame-pointer -fsanitize=address,undefined
include version.mk
GIT_VERSION := $(shell git describe --tags --always --dirty 2>/dev/null)
ifneq ($(GIT_VERSION),)
VERSION := $(GIT_VERSION)
endif
SRC = src/main.cxx src/posix.cxx src/linux_baud.cxx

ifeq ($(STATIC),1)
LDFLAGS += -static
endif

.PHONY: all test test-with-sanitizers clean FORCE

all: convey

convey: $(SRC) src/cli.h src/console.h src/session.h src/endpoint.h src/posix_serial.h src/CLI11.hpp GNUmakefile config.h
	$(CXX) $(CPPFLAGS) -I. -Isrc $(CXXFLAGS) -std=c++17 $(LDFLAGS) -o $@ $(SRC) $(LDLIBS)

config.h: version.mk FORCE
	@printf '%s\n' '#define VERSION "$(VERSION)"' >$@

FORCE:

test: convey
	python3 test/linux_integration.py ./convey

test-with-sanitizers:
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:exitcode=86 \
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1:exitcode=87 \
	$(MAKE) -B test CXXFLAGS="$(SANITIZER_CXXFLAGS)"

clean:
	rm -f convey config.h
