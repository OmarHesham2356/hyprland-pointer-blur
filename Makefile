CXX      ?= g++
CXXFLAGS ?= -O2
CXXSTD   ?= -std=c++23

all: pointer-blur.so

pointer-blur.so: pointer-blur.cpp
	$(CXX) -shared -fPIC $(CXXSTD) $(CXXFLAGS) -DWLR_USE_UNSTABLE -Wno-pmf-conversions \
		-o $@ $< $(shell pkg-config --cflags hyprland)

clean:
	rm -f pointer-blur.so

.PHONY: all clean
