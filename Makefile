CXXFLAGS ?= -O2 -Wall -Wextra -Wpedantic
PKG_CONFIG ?= pkg-config
X11_PACKAGES := x11 xrandr xinerama xft
X11_CFLAGS = $(shell $(PKG_CONFIG) --cflags $(X11_PACKAGES))
X11_LIBS = $(shell $(PKG_CONFIG) --libs $(X11_PACKAGES))

.PHONY: all clean
all: bin/cppwm

bin/cppwm: src/cppwm.cpp Makefile
	$(PKG_CONFIG) --exists $(X11_PACKAGES)
	mkdir -p bin
	$(CXX) $(CPPFLAGS) $(X11_CFLAGS) $(CXXFLAGS) -std=c++26 $< $(LDFLAGS) $(X11_LIBS) $(LDLIBS) -o $@

clean:
	rm -f bin/cppwm
