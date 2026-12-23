#pragma once

#include <filesystem>

namespace ng2::nx {
void LoadSettings(const std::filesystem::path& userRoot);
void ConfigureTitle();
bool TitleSettingsOpen();
}
