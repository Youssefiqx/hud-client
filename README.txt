1) Make a new repo on github.com (name: hud-client, Public or Private).
2) Add file > Upload files. Drag the CONTENTS of this folder (CMakeLists.txt, src, .github) in. Commit.
   If the .github folder does not upload: Add file > Create new file, name it
   .github/workflows/build.yml  and paste the text of build_yml.txt, then Commit.
3) Open the Actions tab. Wait for "build" to go green (3-6 min).
4) Open the run, scroll to Artifacts, download hud-client. Unzip.
5) Open Minecraft to the main menu. Run injector.exe (next to hud.dll).
6) FPS / CPS / Ping appear top-left. Log file: %TEMP%\hud_log.txt (UWP: may be in the game's temp folder).
