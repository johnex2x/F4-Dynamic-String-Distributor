#include "ActivateText.h"

#include "AeHookBytes.h"
#include "Conditions.h"
#include "HookUtil.h"
#include "Manager.h"
#include "Runtime.h"
#include "Settings.h"
#include "core/ConditionState.h"

// ACTI/FLOR/FURN ATTX (activate prompt, index 1, keyed by the base form ID).
//
// Fallout 4 AE stores the text in a global hash map and OG has no known address for that map,
// so this follows FallHook 1.10.163 (src/110163/RuntimeActivationContextHook.cpp and
// RuntimeHudRolloverHook.cpp + RuntimeHudRolloverActionPatch.cpp). Two hooks:
//   1. TESObjectREFR::GetActivateText runs when the player looks at a reference; remember its base form.
//   2. HUDRollover::ShowRollover shows the prompt; while it runs, the action text slot of its
//      parameter block is pointed at the translated string, then put back.
//
// Hook method: both are prologue hooks (HookUtil::InstallPrologueHook), the same method FallHook uses on
// both IDs. HookUtil has no call-site hook for these because no OG call-site address is known, so prologue
// is the only supported method. A conflict is possible if another mod copies the same prologue
// (po3 Floating Subtitles crashed that way on a different function). HookPrologue refuses to install when
// the first bytes contain a relative instruction (call/jmp/RIP-relative), which covers a prologue another
// mod already jump-patched.
namespace
{
	constexpr auto kTypes = std::to_array({
		DSD::TypeOf("ACTI ATTX"),
		DSD::TypeOf("FLOR ATTX"),
		DSD::TypeOf("FURN ATTX"),
	});

	// ShowRolloverParameters +0x08 holds the primary action text (a BSFixedString entry pointer).
	// Offset from FallHook RuntimeHudRolloverActionPatch.cpp kPrimaryActionSlot.
	constexpr std::size_t kActionSlot = 0x08;

	struct Tables
	{
		// Base form ID -> BSFixedStringCS entry pointer (the entries are kept alive by a leaked vector, see Apply)
		boost::unordered_flat_map<std::uint32_t, const void*> entries;
		boost::unordered_flat_map<std::uint32_t, const DSD::Entry*> conditionEntries;
	};

	// Replaced as a whole, so hooks on other threads never see a half-built table
	std::atomic<std::shared_ptr<const Tables>> g_tables;

	std::atomic<DSD::PromptLook> g_lastLook{ DSD::PromptLook{ 0, 0, false } };
	static_assert(decltype(g_lastLook)::is_always_lock_free);
	// True while the current table has an entry with conditions; without one the hook never loads the table
	std::atomic<bool> g_anyConditional{ false };

	// Only conditional evaluations dereference store entries. Drain them before Reload clears the store.
	std::mutex g_conditionLock;
	bool g_conditionsSuspended = false;

#ifdef DSD_TRACE_LOOKS
	// Diagnostic build only (CMake option DSD_TRACE_LOOKS): one line per change of the looked-at reference
	// and per change of what ShowRollover shows, capped so a long session cannot flood the log.
	std::atomic<int> g_traceLines{ 0 };
	[[nodiscard]] bool TraceAllowed() { return g_traceLines.fetch_add(1, std::memory_order_relaxed) < 400; }
#endif

	// TESObjectREFR::GetActivateText(BSString& out), OG Address Library ID 1077221
	// (ID and signature from FallHook src/110163/RuntimeActivationContextHook.cpp, kGetActivateTextID).
	struct GetActivateText
	{
		static bool thunk(RE::TESObjectREFR* a_this, RE::BSStringT<char>& a_out)
		{
			const auto result = func(a_this, a_out);

			const auto base = a_this ? a_this->GetObjectReference() : nullptr;
			const auto baseID = base ? static_cast<std::uint32_t>(base->GetFormID()) : 0u;
			const auto tick = static_cast<std::uint32_t>(::GetTickCount64());
			const auto tables = g_anyConditional.load(std::memory_order_acquire) ? g_tables.load(std::memory_order_acquire) : nullptr;
#ifdef DSD_TRACE_LOOKS
			{
				static std::atomic<std::uint64_t> lastPair{ 0 };
				const auto refID = a_this ? static_cast<std::uint32_t>(a_this->GetFormID()) : 0u;
				const auto pair = (static_cast<std::uint64_t>(refID) << 32) | baseID;
				if (lastPair.exchange(pair) != pair && TraceAllowed()) {
					const auto all = g_tables.load(std::memory_order_acquire);
					logger::info("[Look] GetActivateText ref {:08X} base {:08X} type {:02X} in table {} conditional {} result {} out \"{}\" thread {}",
						refID, baseID, base ? static_cast<unsigned>(base->GetFormType()) : 0u, all && all->entries.contains(baseID),
						all && all->conditionEntries.contains(baseID), result, a_out.c_str() ? a_out.c_str() : "", ::GetCurrentThreadId());
				}
			}
#endif
			if (tables && tables->conditionEntries.contains(baseID)) {
				const std::scoped_lock lock{ g_conditionLock };
				if (g_conditionsSuspended || tables != g_tables.load(std::memory_order_acquire)) {
					return result;
				}
				Conditions::NoteThread("GetActivateText");
				const bool allowed = Conditions::Allows(*tables->conditionEntries.at(baseID), a_this);
#ifdef DSD_TRACE_LOOKS
				if (TraceAllowed()) {
					logger::info("[Look] GetActivateText base {:08X} condition {}", baseID, allowed ? "true" : "false");
				}
#endif
				g_lastLook.store({ baseID, tick, allowed }, std::memory_order_release);
				return result;
			}
			g_lastLook.store({ baseID, tick, false }, std::memory_order_release);
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// HUDRollover::ShowRollover(void* rollover, void* parameters), OG Address Library ID 414044
	// (ID and signature from FallHook src/110163/RuntimeHudRolloverHook.cpp, kShowRolloverID).
	struct ShowRollover
	{
		static void thunk(void* a_this, void* a_parameters)
		{
			// Runs while the crosshair is on something, so the common case is two cheap checks: no recent look, or no translation.
			// The parameter block belongs to the caller and is always writable, so no memory query is needed.
			const void** slot = nullptr;
			const void*  original = nullptr;

			const auto look = g_lastLook.load(std::memory_order_acquire);
			const auto now = static_cast<std::uint32_t>(::GetTickCount64());
			if (a_parameters && look.MayReplace(now, false)) {
				const auto tables = g_tables.load(std::memory_order_acquire);
				const auto baseID = look.base;
				const auto it = tables ? tables->entries.find(baseID) : decltype(tables->entries)::const_iterator{};
				// A reload clears the look before publishing its new table. Recheck conditional
				// permission after acquiring that table so an old grant cannot authorize new text.
				if (tables && it != tables->entries.end() &&
					DSD::PromptMayShow(look, now, !tables->conditionEntries.empty() && tables->conditionEntries.contains(baseID),
						[] { return g_lastLook.load(std::memory_order_acquire); })) {
					const auto field = reinterpret_cast<const void**>(static_cast<std::byte*>(a_parameters) + kActionSlot);
					// Only replace a slot that already holds a string, as FallHook does
					if (*field && reinterpret_cast<std::uintptr_t>(*field) >= 0x10000) {
						slot = field;
						original = *field;
						*field = it->second;
					}
				}
			}

#ifdef DSD_TRACE_LOOKS
			{
				static std::atomic<std::uint64_t> lastShown{ 0 };
				const auto field = a_parameters ? reinterpret_cast<const void**>(static_cast<std::byte*>(a_parameters) + kActionSlot) : nullptr;
				const auto shown = field ? reinterpret_cast<std::uintptr_t>(*field) : 0u;
				const auto key = (static_cast<std::uint64_t>(look.base) << 32) ^ shown ^ (slot ? 1u : 0u);
				if (lastShown.exchange(key) != key && TraceAllowed()) {
					const auto tables = g_tables.load(std::memory_order_acquire);
					const auto baseID = look.base;
					const auto text = field && shown >= 0x10000 ? static_cast<std::string_view>(*reinterpret_cast<const RE::BSFixedStringCS*>(field)) : std::string_view{};
					logger::info("[Look] ShowRollover look base {:08X} age {} ms in table {} conditional {} allowed bit {} replaced {} slot \"{}\" (original \"{}\") thread {}",
						baseID, look.Age(now), tables && tables->entries.contains(baseID), tables && tables->conditionEntries.contains(baseID),
						look.Allowed(), slot != nullptr, text,
						slot && reinterpret_cast<std::uintptr_t>(original) >= 0x10000 ? static_cast<std::string_view>(*reinterpret_cast<const RE::BSFixedStringCS*>(&original)) : std::string_view{},
						::GetCurrentThreadId());
				}
			}
#endif
			func(a_this, a_parameters);

			if (slot) {
				*slot = original;
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace ActivateText
{
	void Install()
	{
		if (!Settings::GetSingleton().activateTextHooks) {
			logger::info("bActivateTextHooks = false: crosshair prompt hooks not installed");
			return;
		}
		if (DSD::GetRuntime() == DSD::Runtime::AE) {
			// AE IDs and the expected bytes: docs/ae-crosscheck.md (GetActivateText, ShowRollover rows). Each hook is checked
			// on its own, so one mismatch leaves the other installed.
			HookUtil::InstallPrologueHookChecked<GetActivateText>(2201128, "TESObjectREFR::GetActivateText", AeHookBytes::kGetActivateText);
			HookUtil::InstallPrologueHookChecked<ShowRollover>(2221994, "HUDRollover::ShowRollover", AeHookBytes::kShowRollover);
			return;
		}
		HookUtil::InstallPrologueHook<GetActivateText>(1077221, "TESObjectREFR::GetActivateText");
		HookUtil::InstallPrologueHook<ShowRollover>(414044, "HUDRollover::ShowRollover");
	}

	void SuspendConditions()
	{
		const std::scoped_lock lock{ g_conditionLock };
		g_conditionsSuspended = true;
		g_lastLook.store({ 0, 0, false }, std::memory_order_release);
	}

	void Apply()
	{
		const auto& store = Manager::GetSingleton().Store();
		// The game string pool entries behind the translated prompts. Intentionally never freed: a hook may
		// still use the previous table after a reload, and releasing them during static destruction at process
		// exit would touch the already torn down string pool. One small vector per Apply (once per data load).
		const auto keepAlive = new std::vector<RE::BSFixedStringCS>();
		auto tables = std::make_shared<Tables>();

		for (const auto type : kTypes) {
			std::size_t applied = 0;
			std::size_t formMissing = 0;
			std::size_t wrongType = 0;
			store.ForEach(type, [&](std::uint32_t a_formID, std::uint32_t, const DSD::Entry& a_entry) {
				const auto form = DSD::LookupFormByID(a_formID);
				if (!form) {
					++formMissing;
					logger::debug("{} {:08X}: form not found", DSD::TypeCodeToString(type), a_formID);
					return;
				}
				// TESFlora and TESFurniture derive from TESObjectACTI. On AE the RTTI type descriptors of the fork are
				// not usable (their IDs are the 1.10.98x ones), so the form type byte is checked instead: ACTI 0x1B,
				// FLOR 0x29, FURN 0x2A, read from the AE form type name table (docs/ae-crosscheck.md).
				const auto formType = form->GetFormType();
				const bool isActivatable = DSD::GetRuntime() == DSD::Runtime::AE ?
				                               (formType == RE::ENUM_FORM_ID::kACTI || formType == RE::ENUM_FORM_ID::kFLOR || formType == RE::ENUM_FORM_ID::kFURN) :
				                               form->As<RE::TESObjectACTI>() != nullptr;
				if (!isActivatable) {
					++wrongType;
					logger::debug("{} {:08X}: form type {} has no activate text", DSD::TypeCodeToString(type), a_formID, form->GetFormTypeString());
					return;
				}
				auto& fixed = keepAlive->emplace_back(a_entry.text.c_str());
				tables->entries.insert_or_assign(a_formID, *reinterpret_cast<const void* const*>(std::addressof(fixed)));
				if (Conditions::Has(a_entry)) {
					tables->conditionEntries.insert_or_assign(a_formID, &a_entry);
				} else {
					tables->conditionEntries.erase(a_formID);
				}
				++applied;
			});
			logger::info("{} : {:>6} activate texts ready, {:>4} form missing, {:>4} wrong type",
				DSD::TypeCodeToString(type), applied, formMissing, wrongType);
		}

		const std::scoped_lock lock{ g_conditionLock };
		g_lastLook.store({ 0, 0, false }, std::memory_order_release);
		const bool anyConditional = !tables->conditionEntries.empty();
		g_tables.store(std::move(tables), std::memory_order_release);
		g_anyConditional.store(anyConditional, std::memory_order_release);
		g_conditionsSuspended = false;
	}
}
