#pragma once

#include "core/TranslationStore.h"

namespace RE { class TESObjectREFR; }

// JSON "conditions" (1.1.0), evaluated like the Skyrim original: Self = Target = the reference that owns the text.
namespace Conditions
{
	// Entries without conditions never enter the evaluator.
	[[nodiscard]] inline bool Has(const DSD::Entry& a_entry) noexcept { return a_entry.HasConditions(); }

	// Compiles every entry of DSD::kConditionTypes that has conditions. Main thread, after each store load.
	void Build(const DSD::TranslationStore& a_store);

	namespace detail
	{
		[[nodiscard]] bool Evaluate(const DSD::Entry& a_entry, RE::TESObjectREFR* a_self);
	}

	// With conditions: true only if they compiled and a_self && TESCondition::IsTrue(a_self, a_self) holds.
	[[nodiscard]] inline bool Allows(const DSD::Entry& a_entry, RE::TESObjectREFR* a_self)
	{
		return !Has(a_entry) || detail::Evaluate(a_entry, a_self);
	}

	// For dialogue option text, the original uses the player as Self.
	[[nodiscard]] bool AllowsForPlayer(const DSD::Entry& a_entry);

	// Logs "main thread" or "thread <id>" the first time each hook site evaluates a condition.
	void NoteThread(const char* a_site);
}
