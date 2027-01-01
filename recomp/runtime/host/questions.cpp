#include "questions.hpp"

#include <SDL3/SDL_messagebox.h>

#include <deque>
#include <mutex>
#include <optional>
#include <vector>

#include "log.hpp"
#include "ui/menu_text.hpp"

namespace qilin::host::questions {
namespace {
std::mutex g_lock;  // (a stop may come from any thread)
std::optional<std::deque<std::string>>& given() {
    static auto* const all = new std::optional<std::deque<std::string>>;  // (read as the process ends)
    return *all;
}
}  // namespace

void answer_with(std::string_view answers) {
    const std::lock_guard lock(g_lock);
    std::deque<std::string>& all = given().emplace();
    while (!answers.empty()) {
        const size_t cut = answers.find(',');
        all.emplace_back(answers.substr(0, cut));
        answers = cut == std::string_view::npos ? std::string_view() : answers.substr(cut + 1);
    }
}

bool answered() {
    const std::lock_guard lock(g_lock);
    return given().has_value();
}

bool ask(const SDL_MessageBoxData& box, int* pressed) {
    {
        const std::lock_guard lock(g_lock);
        if (given()) {
            std::string answer;
            if (!given()->empty()) answer = given()->front(), given()->pop_front();
            int chosen = -1;
            std::string label = "nothing", labels;
            for (int pass = 0; pass < 2 && chosen < 0; ++pass)
                for (int k = 0; k < box.numbuttons; ++k) {
                    const SDL_MessageBoxButtonData& b = box.buttons[k];
                    if (!pass) labels += (k ? ", " : "") + std::string(b.text);
                    if (pass ? (b.flags & SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT) != 0 : answer == b.text)
                        chosen = b.buttonID, label = b.text;
                }
            log_out("qilin_run: asked: %s: %s [%s]: answered %s\n", box.title, box.message, labels.c_str(),
                    label.c_str());
            *pressed = chosen;
            return true;
        }
    }
    // In the player's language. (Not by text::say, whose lock a stop may come under.)
    const auto words = [](const char* english) {
        return text::translate(text::g_language.load(std::memory_order_relaxed), english ? english : "");
    };
    SDL_MessageBoxData shown = box;
    const std::string message = words(box.message);
    std::vector<std::string> labels;
    std::vector<SDL_MessageBoxButtonData> buttons(box.buttons, box.buttons + box.numbuttons);
    for (const SDL_MessageBoxButtonData& b : buttons) labels.push_back(words(b.text));
    for (size_t k = 0; k < buttons.size(); ++k) buttons[k].text = labels[k].c_str();
    shown.message = message.c_str(), shown.buttons = buttons.data();
    return SDL_ShowMessageBox(&shown, pressed);
}

void tell(bool error, const std::string& title, const std::string& text) {
    const SDL_MessageBoxButtonData ok{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT,
                                      0, "OK"};
    const SDL_MessageBoxData box = {error ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_WARNING,
                                    nullptr, title.c_str(), text.c_str(), 1, &ok, nullptr};
    int pressed = 0;
    (void)ask(box, &pressed);
}

}  // namespace qilin::host::questions
