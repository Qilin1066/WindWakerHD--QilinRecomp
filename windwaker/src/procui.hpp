// ProcUI (procui.cpp): the program's foreground, and closing it.
#pragma once

namespace windwaker {

// The player has closed the game: the program is told so at its next
// ProcUIProcessMessages.
void request_exit();
bool exit_requested();
// Whether the program has been told (it uses ProcUI and is closing).
bool program_told_to_exit();

void provide_procui();

}  // namespace windwaker
