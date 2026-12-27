# The program for readers with the RK3566 (InkPad One, Verta, PocketBook Q),
# whose libraries are hard-float. Run from the root of the repository:
#
#   make -f rk3566/Makefile SDK_HEADERS=/SDK/usr/arm-obreey-linux-gnueabi/sysroot/usr
#
# PocketBook publishes no SDK for them. This uses the Zig compiler
# (pip install ziglang==0.15.2) with the headers of SDK-B288. That is sound only
# while we call no InkView or curl function that takes a float or a double by
# value: those are passed differently here. The functions we call are listed in
# inkview.txt and curl.txt; empty libraries are made from the lists to link
# against, so a call that is not there fails the build. Before adding one, look
# at its declaration.

SDK_HEADERS ?= /SDK/usr/arm-obreey-linux-gnueabi/sysroot/usr
ZIG         ?= python3 -m ziglang
# An old glibc, so that the program starts on every firmware of these readers.
CC           = $(ZIG) cc -target arm-linux-gnueabihf.2.23 -mcpu=cortex_a55

OUT   = build/rk3566
APP   = build/audiopocketshelf-rk3566
SRC   = $(wildcard src/core/*.c src/vendor/*.c src/ui/*.c)
OBJ   = $(patsubst src/%.c,$(OUT)/%.o,$(SRC)) $(OUT)/sqlite3.o
STUBS = $(OUT)/stubs/libinkview.so $(OUT)/stubs/libcurl.so

BUILD_ID := $(shell git rev-parse --short HEAD 2>/dev/null || echo dev)$(shell     git diff --quiet HEAD 2>/dev/null || echo +)

# Signed char as in the other build. 64-bit files: the storage may have file
# numbers for which a 32-bit readdir() or stat() fails.
CFLAGS = -Wall -Wextra -Werror=implicit-function-declaration -O2 -std=gnu99 -fsigned-char -D_FILE_OFFSET_BITS=64 \
         -DABS_BUILD_ID=\"$(BUILD_ID)\" -Isrc -isystem $(OUT)/include

.PHONY: all check FORCE
all: $(APP)

# Needs qemu-user-static and libc6-armhf-cross. The program must load, and must
# not where its libraries are missing -- assets/choose.sh relies on both.
QEMU = qemu-arm-static -L /usr/arm-linux-gnueabihf
check: $(APP)
	cp $(OUT)/stubs/libcurl.so $(OUT)/stubs/libcurl.so.4
	$(QEMU) -E LD_LIBRARY_PATH=$(OUT)/stubs $(APP) --check
	! $(QEMU) $(APP) --check 2>/dev/null

$(APP): $(OBJ) $(STUBS)
	$(CC) -s -o $@ $(OBJ) $(STUBS) -lpthread -lm -ldl

$(OUT)/%.o: src/%.c $(OUT)/include/inkview.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/core/version.o: FORCE
FORCE:

# Only these: the C library headers of the SDK must not be found.
$(OUT)/include/inkview.h:
	@mkdir -p $(OUT)/include/curl
	cp $(SDK_HEADERS)/include/curl/*.h $(OUT)/include/curl/
	cp $(SDK_HEADERS)/include/zlib.h $(SDK_HEADERS)/include/zconf.h $(OUT)/include/
	cp $(SDK_HEADERS)/local/include/hwconfig.h $(SDK_HEADERS)/local/include/inkview.h $(OUT)/include/

$(OUT)/stubs/libcurl.so: SONAME = libcurl.so.4
$(OUT)/stubs/libinkview.so: SONAME = libinkview.so
$(OUT)/stubs/lib%.so: rk3566/%.txt
	@mkdir -p $(OUT)/stubs
	sed 's/.*/void &(void) {}/' $< > $(OUT)/stubs/$*.c
	$(CC) -shared -fno-builtin -Wl,-soname,$(SONAME) -o $@ $(OUT)/stubs/$*.c

# SQLite as one file, from the source of go-sqlite3, which carries the
# unchanged amalgamation 3.46.1. The other build uses the library in the SDK.
# Two places have the same files, because GitHub has refused them at times; the
# checksums below decide.
SQLITE_RAW = https://raw.githubusercontent.com/mattn/go-sqlite3/v1.14.24
SQLITE_ZIP = https://proxy.golang.org/github.com/mattn/go-sqlite3/@v/v1.14.24.zip
FETCH      = curl -fsSL --retry 3 --retry-delay 3 -o
$(OUT)/include/sqlite3.h: $(OUT)/include/inkview.h
	{ $(FETCH) $(OUT)/sqlite3.c $(SQLITE_RAW)/sqlite3-binding.c && \
	  $(FETCH) $@.new $(SQLITE_RAW)/sqlite3-binding.h; } || \
	{ $(FETCH) $(OUT)/sqlite3.zip $(SQLITE_ZIP) && \
	  unzip -p $(OUT)/sqlite3.zip '*/sqlite3-binding.c' > $(OUT)/sqlite3.c && \
	  unzip -p $(OUT)/sqlite3.zip '*/sqlite3-binding.h' > $@.new; }
	echo "955d1499fc1ca2b5419065a7be5a7f0f8e05291e9f04296796e9ab788129ef09  $(OUT)/sqlite3.c" | sha256sum -c -
	echo "ae1e3c0b7832b7ce4fdf5b688c9cb94b719156b807cfca3a83db93330af8bd88  $@.new" | sha256sum -c -
	mv $@.new $@

$(OUT)/ui/pbdb.o: $(OUT)/include/sqlite3.h
$(OUT)/sqlite3.o: $(OUT)/include/sqlite3.h
	$(CC) -O2 -fsigned-char -D_FILE_OFFSET_BITS=64 -DSQLITE_OMIT_LOAD_EXTENSION \
		-DSQLITE_THREADSAFE=1 -DHAVE_USLEEP=1 -c $(OUT)/sqlite3.c -o $@
