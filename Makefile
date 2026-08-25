CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Isrc -pthread

test: tests/test_qaconanchat.cpp
	$(CXX) $(CXXFLAGS) -o test_bin tests/test_qaconanchat.cpp
	./test_bin

# The DLL cross-compiles with MinGW-w64 (on ark-host-2, GCC 13). Needs the vendored
# Conan-Api SDK (sdk/include) and links WinHTTP. Run this where MinGW exists, not on the
# host-test box:
MINGW ?= x86_64-w64-mingw32-g++
SDK   ?= sdk/include
dll:
	$(MINGW) -std=c++17 -O2 -shared -Isrc -I$(SDK) -o QAConanChat.dll src/Main.cpp \
	  -static-libgcc -static-libstdc++ -lwinhttp -Wl,--enable-stdcall-fixup

.PHONY: test dll
