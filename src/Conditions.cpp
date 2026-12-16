#include "Conditions.h"

#include "AeHookBytes.h"
#include "Runtime.h"
#include "core/ConditionGrammar.h"

#include <atomic>
#include <bit>
#include <mutex>
#include <stdexcept>

namespace
{
	struct Table
	{
		boost::unordered_flat_map<const DSD::Entry*, RE::TESCondition*> conditions;
		bool ready{ false };
	};

	std::atomic<std::shared_ptr<const Table>> g_table;
	std::atomic<std::uint32_t> g_mainThread{ 0 };

	using ScriptTable = std::span<RE::SCRIPT_FUNCTION, 819>;
	using FunctionIndex = boost::unordered_flat_map<std::string, std::size_t>;

	const auto& IsTrue()
	{
		static const REL::Relocation<bool(const RE::TESCondition*, RE::TESObjectREFR*, RE::TESObjectREFR*)> evaluate{
			REL::ID(DSD::IsAE() ? 2211989 : 1275731)
		};
		return evaluate;
	}

	const auto& FormByEditorID()
	{
		static const REL::Relocation<RE::TESForm*(const RE::BSFixedString&)> lookup{ REL::ID(2193093) };
		return lookup;
	}

	bool EditorIDLookupReady()
	{
		static const bool ready = !DSD::IsAE() || HookUtil::CodeMatches(FormByEditorID().address(), AeHookBytes::kFormByEditorID, "TESForm::GetFormByEditorID");
		return ready;
	}

	bool RefHandleReady()
	{
		static const bool ready = !DSD::IsAE() || HookUtil::CodeMatches(REL::ID(2188676).address(), AeHookBytes::kGetRefHandle, "GetRefHandle");
		return ready;
	}

	std::string_view ReadinessFailure(ScriptTable a_scripts)
	{
		static const bool codeOK = !DSD::IsAE() || HookUtil::CodeMatches(IsTrue().address(), AeHookBytes::kConditionIsTrue, "TESCondition::IsTrue");
		if (!codeOK) {
			return "TESCondition::IsTrue code check failed";
		}
		if (a_scripts[0].output.underlying() != 0x1000 || a_scripts[72].output.underlying() != 0x1048 ||
			!a_scripts[72].functionName || "GetIsID"sv != a_scripts[72].functionName || a_scripts[818].conditionFunction) {
			return "script function table sanity check failed";
		}
		return {};
	}

	constexpr char FoldASCII(char a_ch) noexcept
	{
		return a_ch >= 'A' && a_ch <= 'Z' ? static_cast<char>(a_ch + ('a' - 'A')) : a_ch;
	}

	std::string Lowercase(std::string_view a_text)
	{
		std::string lower{ a_text };
		std::ranges::transform(lower, lower.begin(), FoldASCII);
		return lower;
	}

	RE::TESForm* LookupForm(std::string_view a_text)
	{
		using Kind = DSD::FormRef::Kind;
		const auto parsed = DSD::ParseFormRef(a_text);
		switch (parsed.kind) {
		case Kind::kFormIDPlugin:
			if (const auto handler = DSD::GetDataHandler()) {
				for (const auto file : handler->files) {
					if (file && file->GetCompileIndex() != 0xFF &&
						std::ranges::equal(std::string_view{ file->GetFilename() }, parsed.text, {}, FoldASCII, FoldASCII)) {
						const DSD::PluginInfo plugin{ std::string{ file->GetFilename() }, file->GetCompileIndex(), file->GetSmallFileCompileIndex(), file->IsLight() };
						return DSD::LookupFormByID(DSD::ToRuntimeFormID(plugin, parsed.formID));
					}
				}
			}
			return nullptr;
		case Kind::kFormID:
			return DSD::LookupFormByID(parsed.formID);
		case Kind::kEditorID:
			if (EditorIDLookupReady()) {
				const RE::BSFixedString editorID{ parsed.text.c_str() };
				return DSD::IsAE() ? FormByEditorID()(editorID) : RE::TESForm::GetFormByEditorID(editorID);
			}
			return nullptr;
		case Kind::kPlugin:
			return nullptr;
		}
		return nullptr;
	}

	RE::TESForm* ResolveForm(std::string_view a_text)
	{
		return a_text == "PlayerRef" ? DSD::GetPlayer() : LookupForm(a_text);
	}

	RE::TESObjectREFR* AsReference(RE::TESForm* a_form)
	{
		if (!a_form) {
			return nullptr;
		}
		if (DSD::IsAE()) {
			const auto type = a_form->GetFormType();
			return type == RE::ENUM_FORM_ID::kREFR || type == RE::ENUM_FORM_ID::kACHR ? static_cast<RE::TESObjectREFR*>(a_form) : nullptr;
		}
		return a_form->As<RE::TESObjectREFR>();
	}

	std::int32_t NamedValue(std::string_view a_text, std::initializer_list<std::string_view> a_names)
	{
		const auto it = std::ranges::find(a_names, a_text);
		return it == a_names.end() ? -1 : static_cast<std::int32_t>(it - a_names.begin());
	}

	std::string_view ParseParam(const std::string& a_text, RE::SCRIPT_PARAM_TYPE a_type, void*& a_out)
	{
		using enum RE::SCRIPT_PARAM_TYPE;
		union NumberParam { std::int32_t i; float f; void* p{ nullptr }; } number{};
		try {
			switch (a_type) {
			case kInt:
			case kStage:
			case kRelationshipRank:
			case kAlignment:
			case kCritStage:
			case kCrimeType:
			case kMiscStat:
				number.i = std::stoi(a_text);
				break;
			case kFormType: {
				std::size_t parsed = 0;
				number.i = std::stoi(a_text, &parsed);
				if (parsed != a_text.size()) {
					return "form type names are not supported";
				}
				break;
			}
			case kFloat:
				number.f = std::stof(a_text);
				break;
			case kAxis:
				number.i = NamedValue(a_text, { "X", "Y", "Z" });
				break;
			case kSex:
				number.i = NamedValue(a_text, { "Male", "Female" });
				break;
			case kCastingSource:
				number.i = NamedValue(a_text, { "Left", "Right", "Voice", "Instant" });
				break;
			case kWardState:
				number.i = NamedValue(a_text, { "None", "Absorb", "Break" });
				break;
			case kInventoryObject:
			case kObjectRef:
			case kActorValue:
			case kActor:
			case kSpellItem:
			case kCell:
			case kMagicItem:
			case kSound:
			case kTopic:
			case kQuest:
			case kRace:
			case kClass:
			case kFaction:
			case kGlobal:
			case kFurnitureOrFormList:
			case kObject:
			case kMapMarker:
			case kActorBase:
			case kContainerRef:
			case kWorlOrList:
			case kPackage:
			case kCombatStyle:
			case kMagicEffect:
			case kWeather:
			case kNPC:
			case kOwner:
			case kShaderEffect:
			case kFormList:
			case kMenuIcon:
			case kPerk:
			case kNote:
			case kImageSpaceMod:
			case kImageSpace:
			case kVoiceType:
			case kEncounterZone:
			case kIdleForm:
			case kMessage:
			case kInvObjectOrFormList:
			case kEquipType:
			case kObjectOrFormList:
			case kMusic:
			case kKeyword:
			case kRefType:
			case kLocation:
			case kForm:
			case kShout:
			case kWordOfPower:
			case kBGSScene:
			case kAssociationType:
			case kReferenceEffect:
			case kKnowableForm:
			case kRegion:
			case kAction:
			case kDamageType:
			case kKeywordOrFormlist:
				a_out = ResolveForm(a_text);
				return {};
			default:
				return "unsupported parameter type";
			}
		} catch (const std::invalid_argument&) {
			return a_type == kFormType ? "form type names are not supported" : "invalid numeric parameter";
		} catch (const std::out_of_range&) {
			return "numeric parameter out of range";
		}
		a_out = std::bit_cast<void*>(number);
		return {};
	}

	std::string_view CompileLine(std::string_view a_text, ScriptTable a_scripts, const FunctionIndex& a_index, RE::CONDITION_ITEM_DATA& a_data)
	{
		const auto line = DSD::ParseConditionLine(a_text);
		if (!line) {
			return "invalid condition syntax";
		}

		using Object = RE::CONDITIONITEMOBJECT;
		if (line->subject.empty() || line->subject == "Self") {
			a_data.object = Object::kSelf;
		} else if (line->subject == "Target") {
			a_data.object = Object::kTarget;
		} else if (line->subject == "CombatTarget") {
			a_data.object = Object::kCombatTarget;
		} else {
			if (!RefHandleReady()) {
				return "reference handle code check failed (no fallback to Self)";
			}
			const auto ref = AsReference(ResolveForm(line->subject));
			if (!ref) {
				return "subject reference not found (no fallback to Self)";
			}
			a_data.runOnRef = RE::ObjectRefHandle{ ref };
			a_data.object = Object::kRef;
		}

		const auto it = a_index.find(Lowercase(line->function));
		if (it == a_index.end()) {
			return "unknown condition function";
		}
		// The evaluator uses the table index, not the script output opcode (0x1000 + index).
		a_data.functionData.function = static_cast<RE::SCRIPT_OUTPUT>(it->second);
		const auto& script = a_scripts[it->second];
		const std::array params{ &line->param1, line->param2 ? &*line->param2 : nullptr };
		for (std::size_t i = 0; i < params.size() && i < script.paramCount; ++i) {
			if (params[i]) {
				const auto reason = ParseParam(*params[i], script.parameters[i].paramType.get(), a_data.functionData.param[i]);
				if (!reason.empty()) {
					return reason;
				}
			}
		}
		a_data.condition = static_cast<RE::ENUM_COMPARISON_CONDITION>(line->op);
		a_data.value = line->value;
		a_data.compareOr = line->isOr;
		return {};
	}

	RE::TESCondition* Compile(const DSD::Entry& a_entry, ScriptTable a_scripts, const FunctionIndex& a_functions,
		std::string_view a_type, std::uint32_t a_formID, std::uint32_t a_index)
	{
		// Like upstream, the condition and items stay alive for hooks that may hold an old table.
		std::vector<RE::CONDITION_ITEM_DATA> items;
		for (const auto& text : *a_entry.conditions) {
			RE::CONDITION_ITEM_DATA data{};
			const auto reason = CompileLine(text, a_scripts, a_functions, data);
			if (!reason.empty()) {
				logger::warn("{} {:08X} index {}: condition \"{}\" ignored: {}; the entry will not apply", a_type, a_formID, a_index, text, reason);
				return nullptr;
			}
			items.push_back(data);
		}
		const auto condition = new RE::TESCondition{};
		auto tail = &condition->head;
		for (const auto& data : items) {
			const auto item = new RE::TESConditionItem{};
			item->data = data;
			*tail = item;
			tail = &item->next;
		}
		return condition;
	}
}

namespace Conditions
{
	void Build(const DSD::TranslationStore& a_store)
	{
		g_mainThread.store(::GetCurrentThreadId(), std::memory_order_relaxed);
		if (!a_store.HasConditions()) {
			g_table.store(nullptr, std::memory_order_release);
			logger::info("Conditions: 0 entries with conditions, 0 compiled, 0 ignored");
			return;
		}
		const auto scripts = RE::SCRIPT_FUNCTION::GetScriptFunctions();
		const auto failure = ReadinessFailure(scripts);
		// Check these on the build thread even when there are no explicit subjects or editor IDs.
		EditorIDLookupReady();
		RefHandleReady();

		// Deliberately retain old tables, as well as their compiled conditions, across reloads.
		const auto table = new Table{};
		table->ready = failure.empty();
		FunctionIndex functions;
		if (table->ready) {
			for (std::size_t i = 0; i < scripts.size(); ++i) {
				const auto& script = scripts[i];
				if (script.conditionFunction && script.functionName) {
					functions.try_emplace(Lowercase(script.functionName), i);
				}
			}
		} else {
			logger::error("Conditions: {}", failure);
		}

		std::size_t compiled = 0;
		for (const auto type : DSD::kConditionTypes) {
			const auto name = DSD::TypeCodeToString(type);
			a_store.ForEachConditional(type, [&](std::uint32_t a_formID, std::uint32_t a_index, const DSD::Entry& a_entry) {
				const auto condition = table->ready ? Compile(a_entry, scripts, functions, name, a_formID, a_index) : nullptr;
				table->conditions.emplace(&a_entry, condition);
				compiled += condition != nullptr;
			});
		}
		for (const auto type : a_store.Types()) {
			if (!DSD::SupportsConditions(type)) {
				std::size_t count = 0;
				a_store.ForEachConditional(type, [&](std::uint32_t, std::uint32_t, const DSD::Entry&) { ++count; });
				if (count) {
					logger::warn("{}: {} entries have conditions; this type does not evaluate them, they always apply", DSD::TypeCodeToString(type), count);
				}
			}
		}

		const auto count = table->conditions.size();
		logger::info("Conditions: {} entries with conditions, {} compiled, {} ignored{}{}",
			count, compiled, count - compiled, table->ready ? "" : "; evaluation is OFF: ", failure);
		g_table.store(std::shared_ptr<const Table>{ table, [](const Table*) {} }, std::memory_order_release);
	}

	bool detail::Evaluate(const DSD::Entry& a_entry, RE::TESObjectREFR* a_self)
	{
		if (!a_self) {
			return false;
		}
		const auto table = g_table.load(std::memory_order_acquire);
		if (!table || !table->ready) {
			return false;
		}
		const auto it = table->conditions.find(&a_entry);
		return it != table->conditions.end() && it->second && IsTrue()(it->second, a_self, a_self);
	}

	bool AllowsForPlayer(const DSD::Entry& a_entry)
	{
		if (!Has(a_entry)) {
			return true;
		}
		NoteThread("DialogueOptions");
		return detail::Evaluate(a_entry, DSD::GetPlayer());
	}

	void NoteThread(const char* a_site)
	{
		static std::mutex lock;
		static boost::unordered_flat_set<const char*> seen;
		const std::scoped_lock guard{ lock };
		if (seen.insert(a_site).second) {
			const auto thread = ::GetCurrentThreadId();
			if (thread == g_mainThread.load(std::memory_order_relaxed)) {
				logger::info("Conditions: {} on main thread", a_site);
			} else {
				logger::info("Conditions: {} on thread {}", a_site, thread);
			}
		}
	}
}
