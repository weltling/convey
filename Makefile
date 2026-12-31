
!INCLUDE version.mk
!IF [git describe --tags --always --dirty 2> NUL > convey_gitver.tmp] == 0
!	IF [for /f "usebackq delims=" %v in (convey_gitver.tmp) do @echo VERSION=%v> convey_gitver.mk] == 0
!		INCLUDE convey_gitver.mk
!	ENDIF
!ENDIF


!if "$(CXX)" == ""
CXX=cl.exe
!endif

!if "$(LD)" == ""
LD=link.exe
!endif

CXXFLAGS=/nologo /I. /Isrc /utf-8 /W3 /Zc:__cplusplus /Zc:wchar_t /EHsc /Zi
LDFLAGS=/nologo

EXE_BASE_NAME=convey

!if "$(DEBUG)" == ""
CXXFLAGS=$(CXXFLAGS) /MT /Ox /Fd:$(EXE_BASE_NAME).pdb
LDFLAGS=$(LDFLAGS) 
!else
CXXFLAGS=$(CXXFLAGS) /MTd /Od /DEBUG /D_DEBUG
LDFLAGS=$(LDFLAGS) /DEBUG
!endif

LIBS=user32.lib ws2_32.lib advapi32.lib

OBJ=main.obj win32.obj

all: $(OBJ)
	"$(LD)" $(LDFLAGS) $(OBJ) $(LIBS) /out:$(EXE_BASE_NAME).exe

main.obj: src\main.cxx src\cli.h src\session.h src\CLI11.hpp config.h
	"$(CXX)" $(CXXFLAGS) /c src\main.cxx

win32.obj: src\win32.cxx src\cli.h src\console.h src\session.h src\endpoint.h src\CLI11.hpp
	"$(CXX)" $(CXXFLAGS) /c src\win32.cxx

config.h: version.mk FORCE
	@echo #define VERSION "$(VERSION)">config.h

FORCE:

clean:
	del /f /q *.obj *.exe *.pdb *.ilk config.h convey_gitver.tmp convey_gitver.mk

test: all
	powershell -NoProfile -ExecutionPolicy Bypass -File test\integration.ps1 -Convey $(EXE_BASE_NAME).exe

unit: config.h
	"$(CXX)" $(CXXFLAGS) /Fe:convey_unit_shared.exe test\unit_shared.cxx
	convey_unit_shared.exe
	"$(CXX)" $(CXXFLAGS) /Fe:convey_unit.exe test\unit.cxx $(LIBS)
	convey_unit.exe

