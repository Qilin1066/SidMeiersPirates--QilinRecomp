// The text size the player has set in the system for every app, as a factor: Android's (GameActivity.java), Windows'
// (Settings, Accessibility, Text size) and an iPad's or iPhone's (Settings, Display & Brightness, Text Size, and the
// larger ones under Accessibility). 1 elsewhere. As the program started; the first thread asks first.
#pragma once

namespace qilin::platform {

float system_text_size();

}  // namespace qilin::platform
