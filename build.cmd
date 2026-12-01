@echo off
rem Builds ps5pkg.format (7-Zip/ArcLite format plugin) and ps5img.exe (CLI) into build\.
setlocal
set "ROOT=%~dp0"
if defined VSCMD_VER goto :have_vs
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -products * -latest -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio C++ build tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:have_vs
if not exist "%ROOT%build\obj" mkdir "%ROOT%build\obj"
cd /d "%ROOT%build\obj"
set CFLAGS=/nologo /O2 /MT /EHsc /std:c++17 /W3 /utf-8 /DNDEBUG /DUNICODE /D_UNICODE /DNOMINMAX /I"%ROOT%third_party\7zip-src\CPP" /I"%ROOT%third_party\miniz" /wd4996 /wd4244 /wd4267
set SRC="%ROOT%src\common.cpp" "%ROOT%src\crypto.cpp" "%ROOT%src\pfs.cpp" "%ROOT%src\pfs_write.cpp" "%ROOT%src\exfat.cpp" "%ROOT%src\exfat_write.cpp" "%ROOT%src\ufs2.cpp" "%ROOT%src\ufs2_write.cpp" "%ROOT%src\pkg.cpp" "%ROOT%src\naps.cpp" "%ROOT%src\kraken.cpp" "%ROOT%src\handler.cpp"
cl %CFLAGS% /c %SRC% "%ROOT%src\exports.cpp" "%ROOT%src\guids.cpp" "%ROOT%tools\ps5img.cpp" "%ROOT%tools\pkgmake.cpp" "%ROOT%tools\krakencheck.cpp" || exit /b 1
cl %CFLAGS% /c /TC /wd4146 "%ROOT%third_party\miniz\miniz.c" || exit /b 1
set OBJS=common.obj crypto.obj pfs.obj pfs_write.obj exfat.obj exfat_write.obj ufs2.obj ufs2_write.obj pkg.obj naps.obj kraken.obj handler.obj miniz.obj
link /nologo /DLL /OUT:"%ROOT%build\ps5pkg.format" /DEF:"%ROOT%src\ps5pkg.def" %OBJS% exports.obj oleaut32.lib ole32.lib bcrypt.lib user32.lib || exit /b 1
link /nologo /OUT:"%ROOT%build\ps5img.exe" %OBJS% ps5img.obj pkgmake.obj guids.obj oleaut32.lib ole32.lib bcrypt.lib user32.lib || exit /b 1
link /nologo /OUT:"%ROOT%build\krakencheck.exe" %OBJS% krakencheck.obj guids.obj oleaut32.lib ole32.lib bcrypt.lib user32.lib || exit /b 1
echo built %ROOT%build\ps5pkg.format, %ROOT%build\ps5img.exe and %ROOT%build\krakencheck.exe
