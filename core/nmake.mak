# freeline core — Windows build (MSVC nmake)
#
# Usage from a "Developer Command Prompt for VS":
#   cd D:\freeline\core
#   nmake /f nmake.mak
#
# Produces freeline.dll (and smoke_test.exe). Python's ctypes picks up
# freeline.dll automatically; no install step needed for local use.

CC       = cl
CFLAGS   = /nologo /O2 /W3 /std:c11 /D_CRT_SECURE_NO_WARNINGS
LDFLAGS  = /nologo
DLLFLAGS = /LD

all: freeline.dll smoke_test.exe

freeline.dll: freeline.c freeline.h platform.h
	$(CC) $(CFLAGS) $(DLLFLAGS) /DFREELINE_BUILDING_DLL freeline.c /Fe:freeline.dll

smoke_test.exe: smoke_test.c freeline.c freeline.h platform.h
	$(CC) $(CFLAGS) smoke_test.c freeline.c /Fe:smoke_test.exe

test: smoke_test.exe
	smoke_test.exe

clean:
	-del /Q freeline.dll freeline.exp freeline.lib freeline.obj smoke_test.exe smoke_test.obj 2>nul
