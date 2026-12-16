#pragma once

#include <cstddef>
#include <string_view>

namespace DSD
{
	// A localized field can hold a "<ID=xxxxxxxx>" placeholder prefix. Assigning to it keeps the prefix
	// (CommonLibF4 BSFixedString.h, BGSLocalizedString::operator=), and the buffer it builds also counts the
	// terminating NUL. So the text to compare, and to save for a later write, is what follows the prefix.
	inline constexpr std::size_t kLocalizedPrefixLength = 13;  // BGSLocalizedString::PREFIX_LENGTH (private)

	[[nodiscard]] constexpr std::string_view LocalizedPayload(std::string_view a_text) noexcept
	{
		if (a_text.starts_with("<ID=") && a_text.size() >= kLocalizedPrefixLength) {
			a_text.remove_prefix(kLocalizedPrefixLength);
			if (a_text.ends_with('\0')) {
				a_text.remove_suffix(1);
			}
		}
		return a_text;
	}
}
