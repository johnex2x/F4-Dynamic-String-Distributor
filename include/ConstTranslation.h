#pragma once

#include "core/HandledTypes.h"

namespace RE { class TESForm; class TESFullName; }

// Writes translations into form fields that the game keeps in memory (names, game settings, ...).
// Runs once the game data is ready, and again whenever the game rebuilds forms.
namespace ConstTranslation
{
	// Applies every stored const translation and logs per-type results
	void ApplyAll();

	// Installs the hook that writes an NPC's name before the game copies it to another NPC
	void InstallHooks();

	// Writes the own FULL slot without AddChange; true means the slot exists.
	[[nodiscard]] bool WriteOwnName(RE::TESForm* a_form, const std::string& a_text);
	[[nodiscard]] bool WriteOwnName(RE::TESForm* a_form, const std::string& a_text, bool& a_changed);
	[[nodiscard]] std::optional<std::string> ReadOwnName(RE::TESForm* a_form);

	[[nodiscard]] RE::TESForm* NpcFromFullName(RE::TESFullName* a_name);

	// Type code helpers live in core/HandledTypes.h
	using DSD::IsBaseNameType;
	using DSD::Record;
	using DSD::Signature;
	using DSD::Subrecord;

	// FULL index 0/1 is the form's own name; index > 1 are object template names (ticket 11)
	[[nodiscard]] constexpr bool IsBaseNameIndex(std::uint32_t a_index) noexcept { return a_index <= 1; }
}
