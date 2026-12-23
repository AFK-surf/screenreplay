@for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do @set VS=%%i
@call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
@set PION_WIN_ABI=msvc
@set "CC=C:\Program Files\LLVM\bin\clang.exe"
@set "CXX=C:\Program Files\LLVM\bin\clang++.exe"
mkdir bin
"%PIONC_A%" build --release -o bin\a.exe new031 || exit /b 1
"%PIONC_B%" build --release -o bin\b.exe new031 || exit /b 1
"%PIONC_B%" build --release -o bin\new.exe new || exit /b 1
"%CXX%" -O2 -D_CRT_SECURE_NO_WARNINGS -Iold -o bin\old.exe old\old.cpp old\replay_gif.cpp -lole32 -lwindowscodecs -lpropsys || exit /b 1
