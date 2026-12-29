// Console (PS4) host is excluded from this build; husk-tl-unity-app.c
// references husk_console_loaded_game() to check whether a console game
// holds the JIT region. No console game can be loaded here, so always NULL.
const char *husk_console_loaded_game(void) { return 0; }
