# SpaceCube. BSD-3-Clause.
#   make N=3        -> build/spacecube-3.so   (refuses to overwrite: bump N for every build you load)
#   make hyprpm     -> spacecube.so            (what hyprpm runs, see hyprpm.toml)
#   make test       -> unit checks: the motion engine (unit/engine-test.cpp), the bounded file reader and the Omarchy block file read (unit/statefile-test.cpp), the swipe gate and absolute pointer track (unit/input-test.cpp)
N        ?= dev
TARGET   := build/spacecube-$(N).so
SRC      := $(wildcard src/*.cpp)
OBJ      := $(patsubst src/%.cpp,build/obj/%.o,$(SRC))
CXXFLAGS += -fPIC -O2 -std=c++2b -Wall -Wno-narrowing -Wno-unused-parameter -fno-gnu-unique
CXXFLAGS += $(shell pkg-config --cflags pixman-1 libdrm hyprland pangocairo libinput libudev wayland-server xkbcommon)
LDFLAGS  += -shared $(shell pkg-config --libs glesv2 2>/dev/null)

all: $(TARGET)

$(TARGET): $(OBJ)
	@if [ -e $@ ]; then echo "refusing: $@ exists (bump N)"; exit 1; fi
	nice -n 19 $(CXX) $(OBJ) -o $@ $(LDFLAGS)
	@if readelf -Ws $@ | grep -q UNIQUE; then echo "ERROR: STB_GNU_UNIQUE in $@"; rm -f $@; exit 1; fi
	@echo built $@

build/obj/%.o: src/%.cpp $(wildcard src/*.hpp)
	@mkdir -p build/obj
	nice -n 19 $(CXX) $(CXXFLAGS) -c $< -o $@

# hyprpm rebuilds from clean objects every time (source or Hyprland header updates); manual `make N=...` keeps the
# overwrite guard so a loaded .so is never clobbered. Check: `make hyprpm` three times (once after touching a .cpp):
# each run exits 0, rebuilds from clean objects and gives the same sha256.
hyprpm:
	$(MAKE) clean-obj
	rm -f build/spacecube-hyprpm.so
	$(MAKE) N=hyprpm all
	# never cp over spacecube.so in place: it may be loaded by the running Hyprland (SIGBUS). Write a new file and rename it.
	cp build/spacecube-hyprpm.so spacecube.so.tmp
	mv -f spacecube.so.tmp spacecube.so

clean-obj:
	rm -rf build/obj

clean:
	rm -rf build spacecube.so

.PHONY: all clean clean-obj hyprpm

# motion engine spec checks; before the checks it prints the commit and the engine-test sha256
build/engine-test: unit/engine-test.cpp src/Engine.cpp src/Engine.hpp
	@mkdir -p build
	$(CXX) -std=c++2b -O1 -g -Wall -DSPACECUBE_TESTING -o $@ unit/engine-test.cpp src/Engine.cpp
build/statefile-test: unit/statefile-test.cpp src/StateFile.cpp src/StateFile.hpp
	@mkdir -p build
	$(CXX) -std=c++2b -O1 -g -Wall -o $@ unit/statefile-test.cpp src/StateFile.cpp
build/input-test: unit/input-test.cpp src/InputGates.hpp
	@mkdir -p build
	$(CXX) -std=c++2b -O1 -g -Wall -o $@ unit/input-test.cpp
test: build/engine-test build/statefile-test build/input-test
	@echo "tests $$(git rev-parse --short HEAD 2>/dev/null)$$(git diff --quiet HEAD 2>/dev/null || echo -dirty) engine-test sha256 $$(sha256sum < build/engine-test | cut -c1-64)"
	./build/engine-test
	./build/statefile-test
	./build/input-test
.PHONY: test
