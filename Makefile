PKGS   = gtk4 gtk4-wayland wayland-client libsoup-3.0 json-glib-1.0 mpv epoxy libwebpdemux egl
OPT    ?= -O2 -march=native -pipe
CFLAGS += $(OPT) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          $(shell pkg-config --cflags $(PKGS)) -DTWV_DIR=\"$(CURDIR)\"
LDLIBS  = $(shell pkg-config --libs $(PKGS)) -lm
SRC = $(wildcard src/*.c)
OBJ = $(SRC:src/%.c=build/%.o)

twv: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.c src/twv.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

compile_flags:
	echo "$(CFLAGS)" | tr ' ' '\n' | grep -v '^$$' > compile_flags.txt

clean:
	rm -f build/*.o twv
.PHONY: clean compile_flags
