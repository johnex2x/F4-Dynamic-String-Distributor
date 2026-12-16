#include "core/ConditionGrammar.h"
#include "core/ConditionState.h"
#include "core/LocalizedText.h"

#include <algorithm>
#include <numeric>
#include <vector>

#include <catch2/catch_test_macros.hpp>

using namespace DSD;

TEST_CASE("Condition lines preserve Skyrim grammar captures", "[conditions]")
{
	using enum CompareOp;
	struct Case
	{
		std::string_view input;
		ConditionLine    expected;
	};
	const Case cases[]{
		{ "Self IsOverEncumbered NONE NONE == 1", { "Self", "IsOverEncumbered", "NONE", "NONE", kEqual, 1.0f, false } },
		{ "Self IsInInterior NONE NONE == 0 AND", { "Self", "IsInInterior", "NONE", "NONE", kEqual, 0.0f, false } },
		{ "Self GetIsCurrentWeather KarthspireRedoubtFog NONE == 1", { "Self", "GetIsCurrentWeather", "KarthspireRedoubtFog", "NONE", kEqual, 1.0f, false } },
		{ "PlayerRef GetDistance 0x0001A2B3~Fallout4.esm >= -2.5 OR", { "PlayerRef", "GetDistance", "0x0001A2B3~Fallout4.esm", std::nullopt, kGreaterEqual, -2.5f, true } },
		{ "Self GetStageDone MQ101 10 != 0", { "Self", "GetStageDone", "MQ101", "10", kNotEqual, 0.0f, false } },
		{ "Self GetLevel NONE < 10", { "Self", "GetLevel", "NONE", std::nullopt, kLess, 10.0f, false } },
		{ "Self GetLevel NONE <= 10", { "Self", "GetLevel", "NONE", std::nullopt, kLessEqual, 10.0f, false } },
		{ "Self GetLevel NONE > 10", { "Self", "GetLevel", "NONE", std::nullopt, kGreater, 10.0f, false } },
		// The greedy optional subject takes IsInInterior; the next two words satisfy function and param1.
		{ "IsInInterior NONE NONE == 0", { "IsInInterior", "NONE", "NONE", std::nullopt, kEqual, 0.0f, false } },
		// With the subject absent, the initial \s* can consume leading whitespace.
		{ " Self GetLevel NONE == 1", { "", "Self", "GetLevel", "NONE", kEqual, 1.0f, false } },
		// The final \s* admits whitespace when there is no conjunction; stof reads the numeric prefix.
		{ "Self GetLevel NONE == 1.2.3 ", { "Self", "GetLevel", "NONE", std::nullopt, kEqual, 1.2f, false } },
	};
	for (const auto& [input, expected] : cases) {
		CAPTURE(input);
		const auto actual = ParseConditionLine(input);
		REQUIRE(actual.has_value());
		CHECK(actual->subject == expected.subject);
		CHECK(actual->function == expected.function);
		CHECK(actual->param1 == expected.param1);
		CHECK(actual->param2 == expected.param2);
		CHECK(actual->op == expected.op);
		CHECK(actual->value == expected.value);
		CHECK(actual->isOr == expected.isOr);
	}
}

TEST_CASE("Condition lines reject inputs outside the Skyrim grammar", "[conditions]")
{
	for (const auto input : {
			 "Self GetLevel NONE = 10",
			 "Self GetLevel",
			 "Self GetIsID 0x123~My Mod.esp NONE == 1",
			 "Self GetLevel NONE == .",
			 "Self GetLevel NONE == 1 or",
			 "Self GetLevel NONE == 1 OR ",
		 }) {
		CAPTURE(input);
		CHECK_FALSE(ParseConditionLine(input).has_value());
	}
}

TEST_CASE("Condition form references preserve Skyrim classification and payload", "[conditions]")
{
	using enum FormRef::Kind;
	struct Case
	{
		std::string_view input;
		FormRef          expected;
	};
	const Case cases[]{
		{ "0x1A2B3~Fallout4.esm", { kFormIDPlugin, 0x1A2B3, "Fallout4.esm" } },
		{ "1A2B3~DLCRobot.esm", { kFormIDPlugin, 0x1A2B3, "DLCRobot.esm" } },
		{ "z~My Mod.esp~suffix", { kFormIDPlugin, 0, "My Mod.esp~suffix" } },
		{ "Fallout4.esm", { kPlugin, 0, "Fallout4.esm" } },
		{ "plugin.esuffix", { kPlugin, 0, "plugin.esuffix" } },
		{ "Fallout4.ESM", { kEditorID, 0, "Fallout4.ESM" } },
		{ "0x14", { kFormID, 0x14, {} } },
		{ "0X14", { kFormID, 0x14, {} } },
		{ "0x14z", { kEditorID, 0, "0x14z" } },
		{ "14", { kEditorID, 0, "14" } },
		{ "1A2B3", { kEditorID, 0, "1A2B3" } },
		{ "MQ101", { kEditorID, 0, "MQ101" } },
		{ "PlayerRef", { kEditorID, 0, "PlayerRef" } },
		{ "", { kEditorID, 0, "" } },
	};
	for (const auto& [input, expected] : cases) {
		CAPTURE(input);
		const auto actual = ParseFormRef(input);
		CHECK(actual.kind == expected.kind);
		CHECK(actual.formID == expected.formID);
		CHECK(actual.text == expected.text);
	}
}

TEST_CASE("Only eligible translation types support conditions", "[conditions]")
{
	CHECK(SupportsConditions(TypeOf("NPC_ FULL")));
	CHECK(SupportsConditions(TypeOf("FURN ATTX")));
	CHECK(SupportsConditions(TypeOf("INFO RNAM")));
	CHECK_FALSE(SupportsConditions(TypeOf("WEAP FULL")));
	CHECK_FALSE(SupportsConditions(TypeOf("QUST CNAM")));
	CHECK_FALSE(SupportsConditions(TypeOf("INFO NAM2")));
}

TEST_CASE("cache refreshes on load, table and 60 seconds, in that priority, and is kept otherwise", "[conditions][property]")
{
	using namespace std::chrono_literals;
	using enum CandidateCacheState::Reason;
	const int ids[]{ 0, 1, 2 };
	const CandidateCacheState::Clock::time_point start{};
	CandidateCacheTotals totals;
	for (auto age : { 0ms, 1ms, 59999ms, 60000ms, 3600000ms }) {
		CAPTURE(age.count());
		const auto now = start + age;
		const CandidateCacheState cache{ ids + 1, start };
		// Every combination of the two event inputs; the first applicable reason wins.
		for (bool loaded : { false, true }) {
			for (bool sameTable : { false, true }) {
				const auto reason = (loaded ? cache : CandidateCacheState{}).RefreshReason(sameTable ? ids + 1 : ids + 2, now);
				const auto expected = !loaded ? std::optional{ kLoad } : !sameTable ? std::optional{ kTable } :
					age >= 60s ? std::optional{ kTimer } : std::nullopt;
				CHECK(reason == expected);
				totals.Count(reason);
			}
		}
	}
	// Every tick is either kept or refreshed for exactly one reason.
	CHECK(totals.ticks == 20);
	CHECK(totals.kept == 3);  // ages 0, 1 and 59999 ms with nothing changed
	CHECK(totals.refreshed[static_cast<int>(kLoad)] == 10);
	CHECK(totals.refreshed[static_cast<int>(kTable)] == 5);
	CHECK(totals.refreshed[static_cast<int>(kTimer)] == 2);
	CHECK(std::string_view{ ReasonName(kTimer) } == "60 s");
}

TEST_CASE("conditional names restore the current original for every eight-tick history", "[conditions][property]")
{
	for (unsigned mask = 0; mask < 256; ++mask) {
		std::optional<std::string> original;
		std::string visible = "Codsworth";
		std::string expected = visible;
		for (unsigned i = 0; i < 8; ++i) {
			const bool allowed = (mask & (1u << i)) != 0;
			const auto read = [&] { return std::optional{ visible }; };
			const auto write = [&](const std::string& text) { visible = text; return true; };
			ApplyConditionalName(original, allowed, "嘎抓【你在潛行】", read, write);
			REQUIRE(visible == (allowed ? "嘎抓【你在潛行】" : expected));
			if (!allowed) visible = expected = "external-" + std::to_string(i);
		}
	}
}

TEST_CASE("a localized conditional name keeps one prefix through every eight-tick history", "[conditions][property]")
{
	const std::string prefix = "<ID=0001A2B3>";
	for (unsigned mask = 0; mask < 256; ++mask) {
		CAPTURE(mask);
		std::optional<std::string> original;
		std::string field = prefix + "Nick";
		// BGSLocalizedString::operator= keeps the field's own prefix and counts the terminating NUL
		const auto assign = [&](const std::string& text) {
			field = field.starts_with("<ID=") ? field.substr(0, kLocalizedPrefixLength) + text + '\0' : text;
			return true;
		};
		const auto read = [&] { return std::optional<std::string>{ LocalizedPayload(field) }; };
		for (unsigned i = 0; i < 8; ++i) {
			const bool allowed = (mask & (1u << i)) != 0;
			ApplyConditionalName(original, allowed, "尼克", read, assign);
			REQUIRE(LocalizedPayload(field) == (allowed ? "尼克" : "Nick"));
			REQUIRE(field.rfind("<ID=") == 0);
		}
	}
}

TEST_CASE("a shared base's conditional name does not depend on the reference order", "[conditions][property]")
{
	for (unsigned count = 1; count <= 4; ++count) {
		for (unsigned mask = 0; mask < (1u << count); ++mask) {
			std::vector<unsigned> order(count);
			std::iota(order.begin(), order.end(), 0u);
			do {
				CAPTURE(count, mask, order);
				std::optional<std::string> original;
				std::string visible = "Door";
				const auto read = [&] { return std::optional{ visible }; };
				const auto write = [&](const std::string& text) { visible = text; return true; };
				for (int tick = 0; tick < 2; ++tick) {
					SharedNameDecisions<int> decisions;
					for (const auto ref : order) {
						if (decisions.Undecided(0)) decisions.Add(0, ((mask >> ref) & 1) != 0);
					}
					unsigned writes = 0;
					decisions.ForEach([&](int, bool allowed) {
						++writes;
						ApplyConditionalName(original, allowed, "門", read, write);
					});
					REQUIRE(writes == 1);
					REQUIRE(visible == (mask != 0 ? "門" : "Door"));
				}
			} while (std::next_permutation(order.begin(), order.end()));
		}
	}
}

TEST_CASE("a conditional name saved for one object is never restored onto another with the same form ID", "[conditions]")
{
	// One form ID, two objects in turn: the first was translated and deleted, the second reuses its ID
	std::string alpha = "Alpha", beta = "Beta";
	std::string* field = &alpha;
	const auto read = [&] { return std::optional{ *field }; };
	const auto write = [&](const std::string& text) { *field = text; return true; };
	ConditionalName<int> name;

	CHECK(name.Apply(1, true, "譯名", read, write));
	CHECK(alpha == "譯名");

	field = &beta;
	CHECK(name.Apply(2, true, "譯名", read, write));
	CHECK(beta == "譯名");
	CHECK(name.Apply(2, false, "譯名", read, write));
	CHECK(beta == "Beta");

	// A false answer for a new object with no saved original writes nothing
	std::string gamma = "Gamma";
	field = &gamma;
	CHECK_FALSE(name.Apply(3, false, "譯名", read, write));
	CHECK(gamma == "Gamma");
}

TEST_CASE("prompt look keeps its base, age and permission across clock rollover", "[conditions][property]")
{
	for (auto base : { 0x00034309u, 0xFEFFFFFFu, 0xFFFFFFFFu }) {
		for (auto tick : { 0u, 0x7FFFFFFFu, 0xFFFFFFFFu }) {
			for (bool inside : { true, false }) {
				const PromptLook look{ base, tick, inside };
				CHECK(look.base == base);
				CHECK(look.Allowed() == inside);
				for (auto delta : { 0u, 1u, 999u, 1000u, 1001u, 60000u }) {
					CHECK(look.Age(tick + delta) == delta);
					CHECK(look.MayReplace(tick + delta, true) == (inside && delta <= 1000));
					CHECK(look.MayReplace(tick + delta, false) == (delta <= 1000));
				}
			}
		}
	}
}

TEST_CASE("a conditional prompt shows only for the look that is still published", "[conditions][property]")
{
	for (auto tick : { 0u, 0x7FFFFFFFu, 0xFFFFFFFFu }) {
		CAPTURE(tick);
		const auto now = tick + 500;
		const PromptLook granted{ 0x00034309u, tick, true };
		const PromptLook denied{ 0x00034309u, tick, false };
		// What ShowRollover reads again after acquiring the table, and whether the granted look may then show
		const std::pair<PromptLook, bool> cases[]{
			{ granted, true },                              // nothing changed between the two reads
			{ PromptLook{ 0, 0, false }, false },           // a reload cleared the look before publishing its table
			{ denied, false },                              // same reference and millisecond, condition now false
			{ PromptLook{ 0x00034309u, tick + 1, true }, false },  // a newer look: this frame keeps the original text
			{ PromptLook{ 0x0001F1C6u, tick, true }, false },  // another reference's look
		};
		for (const auto& [published, shows] : cases) {
			CHECK(PromptMayShow(granted, now, true, [&] { return published; }) == shows);
			// A prompt without conditions never depends on the permission bit or a second read
			CHECK(PromptMayShow(granted, now, false, [&] { return published; }));
			CHECK(PromptMayShow(denied, now, false, [&] { return published; }));
		}
		// The first read alone already decides a denied, stale or empty look
		CHECK_FALSE(PromptMayShow(denied, now, true, [&] { return denied; }));
		CHECK_FALSE(PromptMayShow(granted, tick + 1001, true, [&] { return granted; }));
		CHECK_FALSE(PromptMayShow(granted, tick + 1001, false, [&] { return granted; }));
		CHECK_FALSE(PromptMayShow(PromptLook{ 0, tick, true }, now, false, [] { return PromptLook{ 0, 0, false }; }));
	}
}
