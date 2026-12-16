// Integration test against a real Fallout4.esm translation file.
// Path: env DSD_TRANSLATION_ROOT (the DynamicStringDistributor folder), else the default set at configure time.
#include "core/HandledTypes.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <set>

using namespace DSD;

namespace
{
	std::filesystem::path TranslationRoot()
	{
		if (const auto env = std::getenv("DSD_TRANSLATION_ROOT"); env && *env) {
			return env;
		}
		return DSD_DEFAULT_TRANSLATION_ROOT;
	}
}

TEST_CASE("local Fallout4.json loads completely", "[integration]")
{
	const auto root = TranslationRoot();
	if (!std::filesystem::exists(root / "Fallout4.esm" / "Fallout4.json")) {
		SKIP("Fallout4.json not found under " << root.string());
	}

	const std::vector<PluginInfo> loadOrder{ { "Fallout4.esm", 0x00, 0, false } };

	TranslationStore store;
	const auto       start = std::chrono::steady_clock::now();
	const auto       stats = store.Load(root, loadOrder);
	const auto       elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);

	std::size_t stored = 0;
	std::size_t shadowed = 0;
	for (const auto& [type, typeStats] : stats.types) {
		stored += typeStats.stored;
		shadowed += typeStats.shadowed;
	}

	std::cout << std::format("Fallout4.json: {} entries, {} stored, {} shadowed, {} types, {} ms\n",
		stats.entriesRead, stored, shadowed, stats.types.size(), elapsed.count());

	CHECK(stats.filesParsed == 1);
	CHECK(stats.filesFailed == 0);
	CHECK(stats.entriesRead == 118'799);
	CHECK(stats.entriesBadFormID == 0);
	CHECK(stats.entriesBadType == 0);
	CHECK(stats.entriesPluginNotLoaded == 0);
	CHECK(stored + shadowed == 118'799);
	CHECK(stats.types.at(TypeOf("INNR WNAM")).noOriginal == 0);
	CHECK(stats.types.size() == 90);
	CHECK(store.Size() == stored);

	// Spot checks from the file
	const auto gmst = store.Find(TypeOf("GMST DATA"), 0x0024A003, 1);
	REQUIRE(gmst);
	CHECK(gmst->editorID == "sWorkshopMenuLogicText");
	CHECK(gmst->text == "輸電邏輯閘");
}

TEST_CASE("conditional index equals a full filter over Fallout4.json with conditional overrides", "[integration][conditions]")
{
	const auto root = TranslationRoot();
	const auto source = root / "Fallout4.esm" / "Fallout4.json";
	if (!std::filesystem::exists(source)) {
		SKIP("Fallout4.json not found under " << root.string());
	}
	const std::vector<PluginInfo> loadOrder{ { "Fallout4.esm", 0x00, 0, false } };
	struct Key
	{
		TypeCode type;
		std::uint32_t formID, index;
		auto operator<=>(const Key&) const = default;
	};

	// Fallout4.json has no conditions, so it alone would compare two empty lists. Override a spread of its
	// winners: every 40th becomes conditional in overwrite (wins), every 40th + 20 gets an unconditional
	// overwrite row and a conditional row in Fallout4.esm (shadowed), so the index must leave it out.
	std::set<Key> expected;
	std::size_t shadowedRows = 0;
	std::string winners = "[", losers = "[";
	{
		TranslationStore base;
		base.Load(root, loadOrder);
		std::size_t n = 0;
		for (const auto type : base.Types()) {
			if (type == TypeOf("PERK EPF2")) {
				continue;  // keyed by choice too; ForEach does not report it
			}
			base.ForEach(type, [&](std::uint32_t a_id, std::uint32_t a_index, const Entry&) {
				const auto slot = n++ % 40;
				if (slot != 0 && slot != 20) {
					return;
				}
				const auto row = std::format(R"({{"form_id":"{:06X}|Fallout4.esm","type":"{}","index":{},"string":"x")", a_id, TypeCodeToString(type), a_index);
				constexpr std::string_view condition = R"(,"conditions":["PlayerRef IsInInterior NONE NONE == 1"]})";
				if (slot == 0) {
					winners += (winners.size() > 1 ? "," : "") + row + std::string{ condition };
					expected.insert({ type, a_id, a_index });
				} else {
					winners += (winners.size() > 1 ? "," : "") + row + '}';
					losers += (losers.size() > 1 ? "," : "") + row + std::string{ condition };
					++shadowedRows;
				}
			});
		}
	}
	REQUIRE(expected.size() > 1000);

	const auto tree = std::filesystem::temp_directory_path() / std::format("dsd-f4json-{}", std::chrono::steady_clock::now().time_since_epoch().count());
	std::filesystem::create_directories(tree / "Fallout4.esm");
	std::filesystem::create_directories(tree / "overwrite");
	const struct Cleanup
	{
		std::filesystem::path path;
		~Cleanup() { std::filesystem::remove_all(path); }
	} cleanup{ tree };
	std::error_code linkError;
	std::filesystem::create_hard_link(source, tree / "Fallout4.esm" / "Fallout4.json", linkError);
	if (linkError) {
		std::filesystem::copy_file(source, tree / "Fallout4.esm" / "Fallout4.json");
	}
	std::ofstream{ tree / "overwrite" / "conditions.json", std::ios::binary } << winners << ']';
	std::ofstream{ tree / "Fallout4.esm" / "zz_conditions.json", std::ios::binary } << losers << ']';

	TranslationStore store;
	const auto stats = store.Load(tree, loadOrder);
	REQUIRE(stats.filesParsed == 3);
	REQUIRE(stats.filesFailed == 0);

	// Equivalent traversals of every indexed type. Timing is diagnostic, never a pass threshold.
	const auto types = store.Types();
	std::vector<const Entry*> filtered, indexed;
	std::set<Key> indexedKeys;
	const auto before = std::chrono::steady_clock::now();
	for (const auto type : types) {
		store.ForEach(type, [&](auto, auto, const Entry& e) {
			if (e.conditions && !e.conditions->empty()) filtered.push_back(&e);
		});
	}
	const auto middle = std::chrono::steady_clock::now();
	for (const auto type : types) {
		store.ForEachConditional(type, [&](std::uint32_t a_id, std::uint32_t a_index, const Entry& e) {
			indexed.push_back(&e);
			indexedKeys.insert({ type, a_id, a_index });
		});
	}
	const auto after = std::chrono::steady_clock::now();
	REQUIRE(filtered == indexed);
	REQUIRE(indexedKeys == expected);  // conditional winners only; shadowed conditional rows stay out
	REQUIRE(store.HasConditions());
	std::cout << std::format("Conditions: {} winners, {} shadowed conditional rows left out, filter {} ns, index {} ns\n", indexed.size(),
		shadowedRows, std::chrono::duration_cast<std::chrono::nanoseconds>(middle - before).count(),
		std::chrono::duration_cast<std::chrono::nanoseconds>(after - middle).count());
}

TEST_CASE("every type in a local Fallout4.json is handled", "[integration]")
{
	const auto root = TranslationRoot();
	if (!std::filesystem::exists(root / "Fallout4.esm" / "Fallout4.json")) {
		SKIP("Fallout4.json not found under " << root.string());
	}

	const std::vector<PluginInfo> loadOrder{ { "Fallout4.esm", 0x00, 0, false } };

	TranslationStore store;
	const auto       stats = store.Load(root, loadOrder);

	std::set<std::string> unhandled;
	std::size_t           unhandledEntries = 0;
	for (const auto& [type, typeStats] : stats.types) {
		if (!IsHandledType(type)) {
			unhandled.insert(TypeCodeToString(type));
			unhandledEntries += typeStats.stored;
		}
	}

	// LVLI ONAM (87 entries) used to be the one known gap; LeveledListNames hooks its reader (ticket 14).
	// Every type in the file is handled now. This test fails if any type appears that nothing handles.
	CHECK(unhandled.empty());
	CHECK(unhandledEntries == 0);
}

TEST_CASE("IsHandledType covers the rule based and the listed types", "[handled]")
{
	CHECK(IsHandledType(TypeOf("ARMO FULL")));  // base name rule
	CHECK(IsHandledType(TypeOf("REFR FULL")));  // listed: map markers
	CHECK(IsHandledType(TypeOf("ALCH DESC")));  // description rule
	CHECK(IsHandledType(TypeOf("LSCR DESC")));  // listed: load screens
	CHECK(IsHandledType(TypeOf("INGR YNAM")));  // not display text, but counted as skipped
	CHECK(IsHandledType(TypeOf("LVLI ONAM")));  // vtable hook on the override name reader
}
