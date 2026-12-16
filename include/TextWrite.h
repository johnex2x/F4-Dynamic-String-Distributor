#pragma once

#include "core/LocalizedText.h"

// Writes into string fields only when they hold something else. The apply passes run again after every
// save load, and by then nearly every field already holds the translation; comparing is far cheaper than
// re-interning the string in the game's string pool.
namespace TextWrite
{
	// A BGSLocalizedString that still holds a "<ID=...>" prefix keeps it when assigned, so compare behind the prefix
	[[nodiscard]] inline bool Holds(const RE::BGSLocalizedString& a_field, std::string_view a_text)
	{
		const std::string_view current = a_field;
		return current == a_text || DSD::LocalizedPayload(current) == a_text;
	}

	[[nodiscard]] inline bool Holds(const RE::BSFixedStringCS& a_field, std::string_view a_text)
	{
		return static_cast<std::string_view>(a_field) == a_text;
	}

	// Returns true when the field was written, false when it already held a_text
	template <class Field>
	bool Assign(Field& a_field, const std::string& a_text)
	{
		if (Holds(a_field, a_text)) {
			return false;
		}
		a_field = a_text;
		return true;
	}
}
