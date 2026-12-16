#include "core/ConditionGrammar.h"

#include <algorithm>
#include <exception>
#include <locale>
#include <regex>
#include <stdexcept>

namespace
{
	constexpr std::array<std::string_view, 6> kOperators{ "==", "!=", ">", ">=", "<", "<=" };

	std::uint32_t ParseHex(std::string_view a_text)
	{
		try {
			return static_cast<std::uint32_t>(std::stoul(std::string{ a_text }, nullptr, 16));
		} catch (const std::invalid_argument&) {
			return 0;
		} catch (const std::out_of_range&) {
			return 0;
		}
	}
}

namespace DSD
{
	std::optional<ConditionLine> ParseConditionLine(std::string_view a_line)
	try
	{
		static const auto grammar = [] {
			std::regex regex;
			regex.imbue(std::locale::classic());
			regex.assign(R"((\w+)?\s*(\w+)\s+([\w.~]+)(?:\s+([\w.~]+))?\s*([=!<>]+)\s*(-?[\d.]+)\s*(AND|OR)?)");
			return regex;
		}();
		std::match_results<std::string_view::const_iterator> match;
		if (!std::regex_match(a_line.begin(), a_line.end(), match, grammar)) {
			return std::nullopt;
		}

		const auto token = match[5].str();
		const auto op = std::ranges::find(kOperators, std::string_view{ token });
		if (op == kOperators.end()) {
			return std::nullopt;
		}

		return ConditionLine{
			match[1].str(), match[2].str(), match[3].str(),
			match[4].matched ? std::optional{ match[4].str() } : std::nullopt,
			static_cast<CompareOp>(op - kOperators.begin()), std::stof(match[6].str()),
			match[7] == "OR",  // The regex only admits uppercase conjunctions.
		};
	} catch (const std::exception&) {
		return std::nullopt;
	}

	FormRef ParseFormRef(std::string_view a_text)
	{
		using Kind = FormRef::Kind;
		if (const auto separator = a_text.find('~'); separator != std::string_view::npos) {
			return { Kind::kFormIDPlugin, ParseHex(a_text.substr(0, separator)), std::string{ a_text.substr(separator + 1) } };
		}
		if (a_text.find(".es") != std::string_view::npos) {
			return { Kind::kPlugin, 0, std::string{ a_text } };
		}
		if (a_text.starts_with("0x") || a_text.starts_with("0X")) {
			const auto digits = a_text.substr(2);
			if (!digits.empty() && digits.find_first_not_of("0123456789abcdefABCDEF") == std::string_view::npos) {
				return { Kind::kFormID, ParseHex(digits), {} };
			}
		}
		return { Kind::kEditorID, 0, std::string{ a_text } };
	}

	bool SupportsConditions(TypeCode a_type) noexcept
	{
		return std::ranges::find(kConditionTypes, a_type) != kConditionTypes.end();
	}
}
