#pragma once
#include <string>
#include <string_view>
namespace rockjs {
std::u16string convertStringCase(std::u16string_view input, bool upper);
}
