#pragma once

#include <filesystem>
#include <vector>

// A picture of a video, `seconds` in, as macOS shows it on an ordinary screen:
// red, green and blue in sRGB, row by row, `width` x `height` of them.
// Empty when macOS cannot read the file.
std::vector<unsigned char> shownPicture(const std::filesystem::path& file, int width,
                                        int height, double seconds = 0.5);
