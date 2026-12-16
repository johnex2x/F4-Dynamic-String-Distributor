#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "core/TranslationStore.h"   // TypeCode, TypeOf

namespace DSD
{
	// Same order as the game's ENUM_COMPARISON_CONDITION (0..5)
	enum class CompareOp : std::uint8_t { kEqual, kNotEqual, kGreater, kGreaterEqual, kLess, kLessEqual };

	struct ConditionLine
	{
		std::string                subject;   // regex group 1; empty when absent
		std::string                function;  // group 2
		std::string                param1;    // group 3 (always present when the line matches)
		std::optional<std::string> param2;    // group 4
		CompareOp                  op{ CompareOp::kEqual };
		float                      value{ 0.0f };
		bool                       isOr{ false };
	};

	// One "conditions" string. std::nullopt when the line does not match the grammar or the operator is unknown.
	[[nodiscard]] std::optional<ConditionLine> ParseConditionLine(std::string_view a_line);

	// A form reference written in a condition (subject or parameter), same rules as the Skyrim original
	// (CLibUtil distribution::get_record).
	struct FormRef
	{
		enum class Kind : std::uint8_t { kFormIDPlugin, kFormID, kPlugin, kEditorID };
		Kind          kind{ Kind::kEditorID };
		std::uint32_t formID{ 0 };  // kFormIDPlugin, kFormID
		std::string   text;         // kFormIDPlugin: plugin name; kPlugin: the whole string; kEditorID: the whole string
	};
	[[nodiscard]] FormRef ParseFormRef(std::string_view a_text);

	// Types whose "conditions" are evaluated (Fallout 4 names of the Skyrim original's list, plus FURN ATTX)
	inline constexpr std::array kConditionTypes{
		TypeOf("NPC_ FULL"), TypeOf("NPC_ SHRT"), TypeOf("ACTI FULL"), TypeOf("FLOR FULL"),
		TypeOf("ACTI ATTX"), TypeOf("FLOR ATTX"), TypeOf("FURN ATTX"),
		TypeOf("INFO NAM1"), TypeOf("INFO RNAM"), TypeOf("DIAL FULL"),
	};
	[[nodiscard]] bool SupportsConditions(TypeCode a_type) noexcept;
}
