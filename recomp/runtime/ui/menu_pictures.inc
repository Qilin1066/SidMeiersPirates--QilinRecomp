// Pictures of the game: how a screenshot is kept, the ones taken by themselves, films, and the album of them all.
// Included by menu.cpp, in its namespace.

// A picture shown in the menu: Dear ImGui's own copy of it, which its renderer takes over. Kept until the menu itself goes: a
// picture on its way to the window may still have it.
struct Shown {
    Shown(uint32_t width, uint32_t height) {
        data_.Create(ImTextureFormat_RGBA32, int(width), int(height));
        std::memset(data_.Pixels, 0, size_t(data_.GetSizeInBytes()));
        data_.SetStatus(ImTextureStatus_WantCreate);
        data_.UseColors = true;
        ::ImGui::RegisterUserTexture(&data_);
    }
    ~Shown() {
        // (After the backend, which has let go of its part.)
        if (::ImGui::GetCurrentContext()) ::ImGui::UnregisterUserTexture(&data_);
        data_.TexID = ImTextureID_Invalid, data_.BackendUserData = nullptr;
    }
    Shown(const Shown&) = delete;
    Shown& operator=(const Shown&) = delete;
    // `rgba`: across x down pixels, put at left, top.
    void put(const std::vector<uint8_t>& rgba, uint32_t left, uint32_t top, uint32_t across, uint32_t down) {
        for (uint32_t y = 0; y < down; ++y)
            std::copy_n(rgba.data() + size_t(y) * across * 4, size_t(across) * 4, static_cast<uint8_t*>(data_.GetPixelsAt(int(left), int(top + y))));
        ::ImTextureDataQueueUpload(&data_, int(left), int(top), int(across), int(down));
    }
    ImTextureData& data() { return data_; }

    ImTextureData data_;
};

namespace {
// A picture file's pixels, made smaller to fit into width x height. Empty: it can't be read.
gfx::Image read_smaller(const std::filesystem::path& file, uint32_t width, uint32_t height) {
    std::string bytes;
    gfx::Image whole;
    if (!platform::read_file(file, bytes)) return {};
    if (!gfx::jpeg_pixels(bytes, whole.width, whole.height, whole.rgba)) {
        SDL_Surface* const read = SDL_LoadPNG_IO(SDL_IOFromConstMem(bytes.data(), bytes.size()), true);
        SDL_Surface* const rgba = read ? SDL_ConvertSurface(read, SDL_PIXELFORMAT_RGBA32) : nullptr;
        SDL_DestroySurface(read);
        if (!rgba) return {};
        whole.width = uint32_t(rgba->w), whole.height = uint32_t(rgba->h), whole.rgba.resize(size_t(whole.width) * whole.height * 4);
        for (uint32_t y = 0; y < whole.height; ++y)
            std::copy_n(static_cast<const uint8_t*>(rgba->pixels) + size_t(y) * size_t(rgba->pitch), size_t(whole.width) * 4, whole.rgba.data() + size_t(y) * whole.width * 4);
        SDL_DestroySurface(rgba);
    }
    return shrunk(whole, width, height);
}

const char* const kPictureEndings[] = {".png", ".jpg"};
bool is_picture(const std::filesystem::path& file) { return std::ranges::contains(kPictureEndings, file.extension().string(), [](const char* e) { return std::string(e); }); }
}  // namespace

// The album: the pictures in the screenshots folder, a page of them at a time, read on a thread of their own.
struct Album {
    static constexpr uint32_t kAcross = 4, kDown = 3, kPage = kAcross * kDown, kWide = 320, kHigh = 200;
    std::vector<std::string> files;          // the newest first
    std::map<std::string, std::string> words;  // what is written of each
    std::vector<std::string> films;
    std::string open;                        // looked at by itself
    std::optional<std::string> binned;       // what was just put into the bin
    size_t page = 0, in_bin = 0;
    bool listed = false;
    // Of the page that is shown.
    std::array<std::string, kPage> there;
    std::array<ImVec2, kPage> sizes{};
    std::string large_of;
    ImVec2 large_size{};
    std::array<char, 200> line{};

    struct Read {
        std::string file;
        bool large = false;
        gfx::Image image;
    };
    std::mutex mutex;
    std::condition_variable work;
    std::deque<Read> wanted, done;
    bool over = false;
    std::filesystem::path folder;
    std::thread reader;

    explicit Album(std::filesystem::path of) : folder(std::move(of)) {
        try {
            reader = std::thread([this] { read(); });
        } catch (const std::system_error&) {  // (no thread: the names alone)
        }
    }
    ~Album() {
        {
            const std::lock_guard lock(mutex);
            over = true;
        }
        work.notify_all();
        if (reader.joinable()) reader.join();
    }
    Album(const Album&) = delete;
    Album& operator=(const Album&) = delete;
    void read() {
        std::unique_lock lock(mutex);
        for (;;) {
            work.wait(lock, [&] { return over || !wanted.empty(); });
            if (over) return;
            Read each = std::move(wanted.front());
            wanted.pop_front();
            lock.unlock();
            try {
                each.image = read_smaller(folder / native_path(each.file), each.large ? 1600 : kWide, each.large ? 1000 : kHigh);
            } catch (const std::bad_alloc&) {
            }
            lock.lock();
            done.push_back(std::move(each));
        }
    }
    void want(std::string file, bool as_large) {
        const std::lock_guard lock(mutex);
        if (!as_large) std::erase_if(wanted, [](const Read& r) { return !r.large; });
        wanted.push_back({std::move(file), as_large, {}});
        work.notify_all();
    }
    void want_page() {
        {
            const std::lock_guard lock(mutex);
            wanted.clear();
        }
        for (size_t k = 0; k < kPage; ++k) {
            there[k] = page * kPage + k < files.size() ? files[page * kPage + k] : std::string();
            sizes[k] = {};
            const std::lock_guard lock(mutex);
            if (!there[k].empty()) wanted.push_back({there[k], false, {}});
        }
        work.notify_all();
    }
};

// What is known of the pictures, album.txt beside them: a line each, its file and the words, with a tab between them.
std::map<std::string, std::string> Menu::album_words() const {
    if (album_known_) return *album_known_;
    std::map<std::string, std::string>& words = album_known_.emplace();
    std::string text;
    if (!platform::read_file(folder_ / "screenshots" / "album.txt", text)) return words;
    for (size_t from = 0; from < text.size();) {
        const size_t end = std::min(text.find('\n', from), text.size()), tab = text.find('\t', from);
        if (tab < end) words[text.substr(from, tab - from)] = text.substr(tab + 1, end - tab - 1);
        from = end + 1;
    }
    return words;
}
void Menu::keep_album_words(const std::map<std::string, std::string>& words) {
    std::string text;
    for (const auto& [file, line] : words) text += file + "\t" + line + "\n";
    album_known_ = words;
    // (On the files' own thread: the game stood still at each picture until the disk had it.)
    platform::file_writes().post([path = folder_ / "screenshots" / "album.txt", text = std::move(text)]() -> std::string {
        if (!platform::atomic_write(path, text)) qilin::log_error("qilin_run: the album's words couldn't be written\n");
        return {};
    }, platform::kAlbumFileSlot);
}

PictureWords Menu::picture_words() const {
    PictureWords words;
    if (!hooks_.book) return words;
    const CaptainsBook& book = hooks_.book();
    if (!book.under_way) return words;
    words.captain = book.captain, words.date = text::say(book.date);
    if (const CaptainsBook::Port* const port = nearest_port(book)) words.place = port->way.leagues < 10 ? port->name : text::filled("near {0}", {port->name});
    return words;
}

// A name for a picture or film taken now that no file there has. Empty: there is no such folder.
std::string Menu::picture_name(const std::filesystem::path& folder, const char* ending) {
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    SDL_Time now = 0;
    SDL_DateTime at{};
    if (ec || !SDL_GetCurrentTime(&now) || !SDL_TimeToDateTime(now, &at, true)) return {};
    const std::string words = s_.pictures.names ? for_a_name(picture_words().line()) : std::string();
    return screenshot_name(at.year, at.month, at.day, at.hour, at.minute, at.second, [&](const std::string& name) {
        std::error_code none;
        return name == last_screenshot_ || std::filesystem::exists(folder / native_path(name), none);  // (the last may still be being written)
    }, words, ending);
}

// The picture into the screenshots folder, as the player has asked for them; its file's name, or nothing.
std::string Menu::keep_picture(gfx::Image picture, std::string_view words) {
    const std::filesystem::path folder = folder_ / "screenshots";
    if (picture.rgba.empty()) return {};
    const std::string file = picture_name(folder, s_.pictures.jpeg ? ".jpg" : ".png");
    if (file.empty()) return file;
    last_screenshot_ = file;
    if (!words.empty()) {
        auto all = album_words();
        std::string line;
        for (const char c : words) line += uint8_t(c) < 0x20 ? ' ' : c;
        all[file] = line;
        keep_album_words(all);
    }
    if (s_.pictures.clipboard) to_clipboard(picture);
    if (album_) album_->listed = false;
    // On a thread of its own: the game isn't held up.
    if (s_.pictures.jpeg) gfx::write_jpeg_later(qilin::utf8_path(folder / native_path(file)), std::move(picture), s_.pictures.quality);
    else gfx::write_png_later(qilin::utf8_path(folder / native_path(file)), std::move(picture));
    return file;
}

// Windows' programs take a bitmap from there, others a PNG.
void Menu::to_clipboard(const gfx::Image& picture) {
#if defined(_WIN32)
    static const char* kind = "image/bmp";
    auto* const bytes = new std::vector<uint8_t>;
    const uint32_t row = (picture.width * 3 + 3) / 4 * 4, size = row * picture.height;
    const auto le = [&](uint32_t v, int count) {
        for (int k = 0; k < count; ++k) bytes->push_back(uint8_t(v >> (8 * k)));
    };
    bytes->reserve(size_t(size) + 54);
    bytes->push_back('B'), bytes->push_back('M');
    le(size + 54, 4), le(0, 4), le(54, 4), le(40, 4), le(picture.width, 4), le(picture.height, 4), le(1, 2), le(24, 2), le(0, 4), le(size, 4), le(0, 4), le(0, 4), le(0, 4), le(0, 4);
    for (uint32_t y = picture.height; y-- > 0;) {
        const uint8_t* const from = picture.rgba.data() + size_t(y) * picture.width * 4;
        for (uint32_t x = 0; x < picture.width; ++x) bytes->insert(bytes->end(), {from[x * 4 + 2], from[x * 4 + 1], from[x * 4]});
        bytes->resize(bytes->size() + row - picture.width * 3);
    }
#else
    static const char* kind = "image/png";
    auto* const bytes = new std::vector<uint8_t>(gfx::png(picture));
#endif
    const auto give = [](void* data, const char*, size_t* count) -> const void* {
        const auto* const all = static_cast<const std::vector<uint8_t>*>(data);
        return *count = all->size(), all->data();
    };
    if (!SDL_SetClipboardData(give, [](void* data) { delete static_cast<std::vector<uint8_t>*>(data); }, bytes, &kind, 1))
        qilin::log_error("qilin_run: the picture couldn't go to the clipboard (%s)\n", SDL_GetError());
}

// ---------------------------------------------------- by itself, and by keys
// Something great was done: a picture a moment later, when it is to be seen, and never one after another.
void Menu::look_for_moments(uint64_t now) {
    if (open_ || !hooks_.moment) return;
    if (std::string what = hooks_.moment(); !what.empty() && s_.pictures.moments && now >= moment_rest_) moment_ = std::move(what), moment_at_ = now + 700, moment_rest_ = now + 20000;
    if (!moment_at_ || now < moment_at_) return;
    moment_at_ = 0;
    uint32_t width = 0, height = 0;
    window_.pixel_size(&width, &height);
    gfx::Image picture = renderer_.read_presented(width, height);
    for (size_t k = 3; k < picture.rgba.size(); k += 4) picture.rgba[k] = 255;
    if (const std::string file = keep_picture(std::move(picture), picture_words().line() + ": " + moment_); !file.empty()) banner("A picture of this moment: screenshots/" + file, "screenshot");
}

bool Menu::picture_key(const SDL_Event& e) {
    if (e.type != SDL_EVENT_KEY_DOWN || e.key.repeat || open_ || capture_ >= 0 || typing_) return false;
    const auto& pics = s_.pictures;
    const char* const pressed = SDL_GetScancodeName(e.key.scancode);
    const auto is = [&](const std::string& key) { return !key.empty() && pressed && SDL_strcasecmp(pressed, key.c_str()) == 0; };
    if (is(pics.photo_key) && hooks_.photo) return ask_photo(), true;
    if (is(pics.film_key) && pics.film && hooks_.film_save) return save_film(), true;
    if (is(pics.record_key) && hooks_.film_record) return record_film(), true;
    return false;
}
void Menu::save_film() {
    const std::filesystem::path folder = folder_ / "films";
    const std::string file = picture_name(folder, ".avi");
    if (file.empty() || !hooks_.film_save(folder / native_path(file))) banner("There is nothing of the game to save as a film yet.", "film");
    else last_screenshot_ = file, banner("The last seconds are being saved.", "film");
}
void Menu::record_film() {
    if (hooks_.film_records && hooks_.film_records()) {
        hooks_.film_record({});
        return banner("The film ends here.", "film");
    }
    const std::filesystem::path folder = folder_ / "films";
    const std::string file = picture_name(folder, ".avi");
    if (!file.empty()) hooks_.film_record(folder / native_path(file));
    last_screenshot_ = file;
    banner(file.empty() ? "The film couldn't be begun." : "A film is being made: the same key ends it.", "film");
}

// ------------------------------------------------------------ the options
void Menu::picture_options() {
    using platform::Settings;
    auto& pics = s_.pictures;
    static const Settings::Pictures kUsual{};
    const auto mine = [&](auto Settings::Pictures::*of) {
        part();
        if (std::exchange(part_, false) && pics.*of != kUsual.*of) return pics.*of = kUsual.*of, changed();
        if (pics.*of != kUsual.*of) mark_changed();
    };
    if (ImGui::Checkbox("Save them as JPEG files", &pics.jpeg)) changed();
    mine(&Settings::Pictures::jpeg);
    if (pics.jpeg) {
        int quality = int(pics.quality);
        if (ImGui::SliderInt("How good the JPEG files are", &quality, 50, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) pics.quality = uint32_t(quality), changed();
        mine(&Settings::Pictures::quality);
    }
    if (ImGui::Checkbox("The captain, the place and the date in their names", &pics.names)) changed();
    mine(&Settings::Pictures::names);
    if (ImGui::Checkbox("A copy to the clipboard", &pics.clipboard)) changed();
    mine(&Settings::Pictures::clipboard);
    if (hooks_.moment) {
        if (ImGui::Checkbox("A picture by itself at great moments", &pics.moments)) changed();
        mine(&Settings::Pictures::moments);
    }

    if (hooks_.photo) {
        ImGui::SeparatorText("Photo mode");
        if (ImGui::Button("Stand still for a photo")) ask_photo();
        dim_beside("(the game waits while you turn the camera)");
        play_key_row("Its key", kPhotoCapture);
    }
    if (hooks_.film_save) {
        ImGui::SeparatorText("Films");
        if (ImGui::Checkbox("Keep the last seconds for a film", &pics.film)) changed();
        mine(&Settings::Pictures::film);
        if (pics.film) {
            int seconds = int(pics.film_seconds);
            if (ImGui::SliderInt("How many", &seconds, int(Settings::Pictures::kShortest), int(Settings::Pictures::kLongest), "%d", ImGuiSliderFlags_AlwaysClamp)) pics.film_seconds = uint32_t(seconds), changed();
            mine(&Settings::Pictures::film_seconds);
            if (ImGui::Button("Save them now")) save_film();
            play_key_row("The key that saves them", kFilmCapture);
        }
        const bool records = hooks_.film_records && hooks_.film_records();
        if (ImGui::Button(records ? "End the film" : "Begin a film")) record_film();
        play_key_row("The key that begins and ends one", kRecordCapture);
        static const char* const kRates[] = {"15 a second", "30 a second", "60 a second"};
        int rate = pics.film_rate == 15 ? 0 : pics.film_rate == 60 ? 2 : 1;
        if (list("A film's pictures", &rate, kRates, 3)) pics.film_rate = 15u << rate, changed();
        mine(&Settings::Pictures::film_rate);
        static const char* const kLines[] = {"480 lines", "720 lines", "1080 lines"};
        int lines = pics.film_lines == 480 ? 0 : pics.film_lines == 1080 ? 2 : 1;
        if (list("A film's size", &lines, kLines, 3)) pics.film_lines = lines == 0 ? 480 : lines == 2 ? 1080 : 720, changed();
        mine(&Settings::Pictures::film_lines);
        if (ImGui::Checkbox("With the game's sound", &pics.film_sound)) changed();
        mine(&Settings::Pictures::film_sound);
#if !defined(QILIN_MENU_HANDHELD)
        if (ImGui::Button("Open the films folder")) open_folder(folder_ / "films");
#endif
    }
}

// ------------------------------------------------------------- the album
void Menu::list_album() {
    Album& a = *album_;
    const std::filesystem::path folder = folder_ / "screenshots";
    a.listed = true, a.files.clear(), a.films.clear(), a.in_bin = 0, a.words = album_words();
    std::error_code ec;
    const auto each_of = [&](const std::filesystem::path& of, auto&& take) {
        for (std::filesystem::directory_iterator it(of, ec), end; !ec && it != end; it.increment(ec))
            if (std::error_code none; it->is_regular_file(none)) take(it->path());
    };
    each_of(folder, [&](const std::filesystem::path& p) { if (is_picture(p)) a.files.push_back(qilin::utf8_path(p.filename())); });
    each_of(folder / "bin", [&](const std::filesystem::path& p) { a.in_bin += is_picture(p); });
    each_of(folder_ / "films", [&](const std::filesystem::path& p) { if (p.extension() == ".avi") a.films.push_back(qilin::utf8_path(p.filename())); });
    std::ranges::sort(a.files, std::greater<>()), std::ranges::sort(a.films, std::greater<>());
    a.page = std::min(a.page, a.files.empty() ? 0 : (a.files.size() - 1) / Album::kPage);
    a.want_page();
}

void Menu::album_part() {
    if (indexing_) return;
    if (!album_) album_ = std::make_shared<Album>(folder_ / "screenshots");
    Album& a = *album_;
    if (!a.listed) list_album();
    const std::filesystem::path folder = folder_ / "screenshots";
    std::deque<Album::Read> done;
    {
        const std::lock_guard lock(a.mutex);
        done.swap(a.done);
    }
    for (Album::Read& r : done) {
        used_at_ = SDL_GetTicks();
        if (r.image.rgba.empty()) continue;
        const ImVec2 size(float(r.image.width), float(r.image.height));
        if (r.large) {
            if (r.file != a.open) continue;
            if (!album_large_) album_large_ = std::make_shared<Shown>(1600, 1000);
            album_large_->put(r.image.rgba, 0, 0, r.image.width, r.image.height);
            a.large_of = r.file, a.large_size = size;
        } else if (const auto at = std::ranges::find(a.there, r.file); at != a.there.end()) {
            const uint32_t k = uint32_t(at - a.there.begin());
            if (!album_small_) album_small_ = std::make_shared<Shown>(Album::kWide * Album::kAcross, Album::kHigh * Album::kDown);
            album_small_->put(r.image.rgba, k % Album::kAcross * Album::kWide, k / Album::kAcross * Album::kHigh, r.image.width, r.image.height);
            a.sizes[k] = size;
        }
    }
    {
        const std::lock_guard lock(a.mutex);
        if (!a.wanted.empty()) used_at_ = SDL_GetTicks();
    }

#if defined(QILIN_MENU_HANDHELD)
    if (a.files.empty() && a.films.empty()) dim("No pictures yet.");
#else
    if (a.files.empty() && a.films.empty()) dim("No pictures yet. F12 takes one.");
#endif
    if (!a.open.empty()) return album_picture(a);
    const float room = ::ImGui::GetContentRegionAvail().x, gap = ::ImGui::GetStyle().ItemSpacing.x;
    const int across = room < 30 * ::ImGui::GetFontSize() ? 2 : int(Album::kAcross);
    const float wide = (room - gap * float(across - 1)) / float(across), high = wide * Album::kHigh / Album::kWide;
    for (uint32_t k = 0; k < Album::kPage && !a.there[k].empty(); ++k) {
        if (int(k) % across) ::ImGui::SameLine();
        ::ImGui::PushID(int(k));
        const ImVec2 at = ::ImGui::GetCursorScreenPos();
        if (::ImGui::InvisibleButton("##picture", ImVec2(wide, high), ImGuiButtonFlags_EnableNav)) {
            a.open = a.there[k];
            std::snprintf(a.line.data(), a.line.size(), "%s", a.words[a.open].c_str());
            a.want(a.open, true);
        }
        const bool on = ::ImGui::IsItemHovered() || ::ImGui::IsItemFocused();
        ImDrawList* const dl = ::ImGui::GetWindowDrawList();
        dl->AddRectFilled(at, ImVec2(at.x + wide, at.y + high), IM_COL32(0, 0, 0, 90));
        if (const ImVec2 size = a.sizes[k]; size.x > 0 && album_small_) {
            const float by = std::min(wide / size.x, high / size.y), w = size.x * by, h = size.y * by;
            const ImVec2 from(at.x + (wide - w) / 2, at.y + (high - h) / 2);
            constexpr float kW = float(Album::kWide * Album::kAcross), kH = float(Album::kHigh * Album::kDown);
            const float u = float(k % Album::kAcross * Album::kWide), v = float(k / Album::kAcross * Album::kHigh);
            dl->AddImage(album_small_->data().GetTexRef(), from, ImVec2(from.x + w, from.y + h), ImVec2(u / kW, v / kH), ImVec2((u + size.x - 0.5f) / kW, (v + size.y - 0.5f) / kH));
        }
        if (on) {
            dl->AddRect(at, ImVec2(at.x + wide, at.y + high), IM_COL32(255, 217, 102, 255), 0, 2);
            const std::string& line = a.words[a.there[k]];
            ::ImGui::SetItemTooltip("%s", (a.there[k] + (line.empty() ? "" : "\n" + line)).c_str());
        }
        ::ImGui::PopID();
    }
    const size_t pages = (a.files.size() + Album::kPage - 1) / Album::kPage;
    if (pages > 1) {
        ImGui::BeginDisabled(!a.page);
        if (ImGui::Button("Newer")) --a.page, a.want_page();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(a.page + 1 >= pages);
        if (ImGui::Button("Older")) ++a.page, a.want_page();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Text("%d of %d", int(a.page + 1), int(pages));
    }
    if (a.binned && ImGui::Button("Bring back the picture just removed")) {
        std::error_code ec;
        std::filesystem::rename(folder / "bin" / native_path(*a.binned), folder / native_path(*a.binned), ec);
        a.binned.reset(), a.listed = false;
    }
    if (a.in_bin) {
        if (confirmed_button("Empty the pictures' bin", "The pictures you removed are deleted for good.", "Delete them")) {
            std::error_code ec;
            std::filesystem::remove_all(folder / "bin", ec);
            a.binned.reset(), a.listed = false;
        }
    }
#if !defined(QILIN_MENU_HANDHELD)
    if (ImGui::Button("Open the screenshots folder")) open_folder(folder);
    if (!a.films.empty()) {
        ImGui::SeparatorText("Films");
        for (const std::string& film : a.films)
            if (ImGui::own_choice(film.c_str())) open_file_outside(folder_ / "films" / native_path(film));
        dim("(a film opens in your system's own player)");
    }
#endif
}

void Menu::album_picture(Album& a) {
    const std::filesystem::path folder = folder_ / "screenshots";
    const auto at = std::ranges::find(a.files, a.open);
    const auto go = [&](std::ptrdiff_t by) {
        a.open = *(at + by);
        std::snprintf(a.line.data(), a.line.size(), "%s", a.words[a.open].c_str());
        a.want(a.open, true);
    };
    if (ImGui::Button("Back to the album")) return a.open.clear();
    if (at == a.files.end()) return a.open.clear();
    ImGui::SameLine();
    ImGui::BeginDisabled(at == a.files.begin());
    const bool newer = ImGui::Button("Newer");
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(at + 1 == a.files.end());
    const bool older = ImGui::Button("Older");
    ImGui::EndDisabled();
    const ImVec2 room(::ImGui::GetContentRegionAvail().x, std::max(0.6f * ::ImGui::GetWindowHeight(), 8 * ::ImGui::GetFontSize()));
    if (album_large_ && a.large_of == a.open) {
        const float by = std::min(room.x / a.large_size.x, room.y / a.large_size.y);
        ::ImGui::Image(album_large_->data().GetTexRef(), ImVec2(a.large_size.x * by, a.large_size.y * by), ImVec2(0, 0), ImVec2((a.large_size.x - 0.5f) / 1600, (a.large_size.y - 0.5f) / 1000));
    } else {
        ::ImGui::Dummy(ImVec2(room.x, room.y / 2));
    }
    ::ImGui::TextUnformatted(a.open.c_str());
    (void)ImGui::InputText("What is to be seen", a.line.data(), a.line.size());
    if (::ImGui::IsItemDeactivatedAfterEdit()) {
        a.words[a.open] = a.line.data();
        std::erase_if(a.words, [](const auto& each) { return each.second.empty(); });
        keep_album_words(a.words);
    }
#if !defined(QILIN_MENU_HANDHELD)
    if (ImGui::Button("Open it outside the game")) open_file_outside(folder / native_path(a.open));
    beside(button_width("Remove it"));
#endif
    if (ImGui::Button("Remove it")) {
        std::error_code ec;
        std::filesystem::create_directories(folder / "bin", ec);
        std::filesystem::rename(folder / native_path(a.open), folder / "bin" / native_path(a.open), ec);
        if (ec) return banner("The picture couldn't be removed.", "album");
        a.binned = a.open, a.listed = false;
        return a.open.clear();
    }
    if (newer) go(-1);
    else if (older) go(1);
}

void Menu::open_file_outside(const std::filesystem::path& file) {
#if !defined(QILIN_MENU_HANDHELD)
    if (!SDL_OpenURL(folder_url(file).c_str())) banner("The system couldn't open the file.");
#else
    (void)file;
#endif
}
