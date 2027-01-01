// What the player is asked or told in a box of the system's. A run nobody watches (--unseen) has its answers given
// beforehand (--answers) and never shows one.
#pragma once

#include <string>
#include <string_view>

struct SDL_MessageBoxData;

namespace qilin::host::questions {

// From now on no box is shown. `answers`: the buttons pressed, by their labels, one a question, with commas between:
// "Copy them,No". An empty one, one the box doesn't have, and all after the last are what Escape presses.
void answer_with(std::string_view answers);
bool answered();  // whether that was called: nobody is there, and nothing of the system's is to come up

// As SDL_ShowMessageBox: false where no box could be shown. Each question and its answer is in the log of a run with
// answers.
bool ask(const SDL_MessageBoxData& box, int* pressed);
// A box with OK alone.
void tell(bool error, const std::string& title, const std::string& text);

}  // namespace qilin::host::questions
