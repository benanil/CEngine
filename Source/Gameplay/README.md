# Gameplay template

The smallest gameplay module CEngine runs with. Copy it and make your own.

- `GameplayModule.c`: the function table the engine calls (`Include/ScriptModule.h`), every function is optional.
- `Gameplay.c`: module code with a state block that survives hot reload.
- `Scripts/Name.c`: one script per file, defines `const ScriptDesc Script_Name` (`Include/Script.h`), found by CMake.

## Using your own repository

Clone it to `Source/Game` (ignored by CEngine's git). CMake builds `Source/Game` instead of this folder when
`Source/Game/GameplayModule.c` exists, and reconfigures by itself on the next build.

    git clone <your gameplay repository> Source/Game

To pick another folder, configure with `-DCENGINE_GAMEPLAY_DIR=path`. Delete the build folder's cached value
(`-UCENGINE_GAMEPLAY_DIR`) to go back to the automatic choice.
