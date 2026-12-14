WIND ?= $(if $(wildcard ../bin/wind),../bin/wind,wind)
PKGS = gtk+-3.0 gstreamer-1.0
CFLAGS ?= -O2 -Wall -Wextra

.PHONY: all check clean
all: windview

check:
	$(WIND) check main.wnd

windview: $(wildcard *.wnd bindings/*.windbind native/*.h) .build/libwindview.a
	cd .build && CPATH="$(CURDIR)/native" LIBRARY_PATH="$(CURDIR)/.build" $(if $(findstring /,$(WIND)),$(abspath $(WIND)),$(WIND)) build --cc ../link.sh ../main.wnd
	mv .build/app $@

.build/libwindview.a: $(patsubst native/%.c,.build/%.o,$(wildcard native/*.c))
	$(AR) rcs $@ $^

.build/%.o: native/%.c $(wildcard native/*.h)
	@mkdir -p .build
	$(CC) $(CFLAGS) $$(pkg-config --cflags $(PKGS)) -c $< -o $@

clean:
	rm -rf .build windview
