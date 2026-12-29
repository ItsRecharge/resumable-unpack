CXXFLAGS ?= -O2 -Wall -Wextra
unpack: unpack.cpp LzmaDec.o
	$(CXX) -std=c++17 $(CXXFLAGS) -o $@ $^
LzmaDec.o: lzma/LzmaDec.c
	$(CC) -O2 -c -o $@ $<
test: unpack
	python3 tests/test.py
clean:
	rm -f unpack LzmaDec.o
.PHONY: test clean
