// fakeffmpeg.cpp -- a decoy that is named ffmpeg.exe, exits 0, and is not ffmpeg.
//
// Used by locatetest scenario C (and locate_regression.py scenario A): the
// candidate probe must reject it because its output never contains
// "ffmpeg version". Keep this file ASCII-only for the same reason
// build-locatetest.bat is: clang reads it as UTF-8 and cmd chokes on the rest.
#include <cstdio>

int main(int, char**) {
    std::printf("hello from a shell that is not ffmpeg\n");
    return 0;
}
