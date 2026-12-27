WIND ?= $(if $(wildcard ../bin/wind),../bin/wind,wind)
WNDPKG ?= $(if $(wildcard ../bin/wndpkg),../bin/wndpkg,wndpkg)
PKGS = gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0
CFLAGS ?= -O2 -Wall -Wextra

.PHONY: all package check clean
all: windview

package: .build/package/wind.toml

.build/package/wind.toml: bindings/wind.toml.in .build/libwindview.a native/windview.h
	mkdir -p .build/package/include .build/package/lib
	cp native/windview.h .build/package/include/
	cp .build/libwindview.a .build/package/lib/
	sed "s/@SHA256@/$$(sha256sum .build/libwindview.a | cut -d' ' -f1)/" $< > $@

wind.lock: .build/package/wind.toml
	@mkdir -p .build/env
	# Keep wndpkg from resolving the previous lock in the parent project.
	@touch .build/env/wind.toml
	@rm -f .build/env/wind.lock
	cd .build/env && $(if $(findstring /,$(WNDPKG)),$(abspath $(WNDPKG)),$(WNDPKG)) install --offline --local ../package
	mv .build/env/wind.lock $@

check: wind.lock
	$(WIND) check main.wnd

windview: $(wildcard *.wnd) wind.lock
	cd .build && $(if $(findstring /,$(WIND)),$(abspath $(WIND)),$(WIND)) build ../main.wnd
	mv .build/app $@

.build/libwindview.a: $(patsubst native/%.c,.build/%.o,$(wildcard native/*.c))
	$(AR) rcs $@ $^

.build/%.o: native/%.c $(wildcard native/*.h)
	@mkdir -p .build
	$(CC) $(CFLAGS) $$(pkg-config --cflags $(PKGS)) -c $< -o $@

clean:
	rm -rf .build wind.lock wind.lock.guard windview
