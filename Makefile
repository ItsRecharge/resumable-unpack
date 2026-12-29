CXXFLAGS ?= -O2 -Wall -Wextra
WIN = x86_64-w64-mingw32-
HDRS = engine.h platform.h stages.h archive.h
CORE = engine.cpp archive.cpp stages.cpp

unpack: unpack.cpp $(CORE) platform_posix.cpp LzmaDec.o Bra86.o $(HDRS)
	$(CXX) -std=c++17 $(CXXFLAGS) -o $@ $(filter %.cpp %.o,$^)
%.o: lzma/%.c
	$(CC) -O2 -c -o $@ $<

# Windows programs: needs the mingw-w64 cross-compiler
windows: unpack.exe ResumableUnpack.exe
unpack.exe: unpack.cpp $(CORE) platform_win.cpp LzmaDec.w.o Bra86.w.o app.w.o $(HDRS)
	$(WIN)g++ -std=c++17 -DUNICODE -D_WIN32_WINNT=0x0601 $(CXXFLAGS) -municode -static -s -o $@ $(filter %.cpp %.o,$^)
ResumableUnpack.exe: gui_win.cpp $(CORE) platform_win.cpp LzmaDec.w.o Bra86.w.o app.w.o $(HDRS)
	$(WIN)g++ -std=c++17 -DUNICODE -D_WIN32_WINNT=0x0601 $(CXXFLAGS) -municode -mwindows -static -s -o $@ $(filter %.cpp %.o,$^) -lcomctl32 -lcomdlg32 -lole32 -lshell32
%.w.o: lzma/%.c
	$(WIN)gcc -O2 -c -o $@ $<
app.w.o: app.rc app.manifest
	$(WIN)windres -o $@ $<

test: unpack
	python3 tests/test.py ./unpack
test-wine: unpack.exe
	python3 tests/test.py wine ./unpack.exe
clean:
	rm -f unpack *.exe *.o
.PHONY: windows test test-wine clean
