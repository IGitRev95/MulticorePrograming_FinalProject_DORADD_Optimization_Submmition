
@REM if "%~1"=="" (
@REM 	echo Usage: build.bat ^<java-source-directory^>
@REM 	exit /b 1
@REM )

@REM javac "%~1\*.java" --release=8
javac "*.java" --release=8
