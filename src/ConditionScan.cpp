#include "ConditionScan.h"

#include "AeHookBytes.h"
#include "Conditions.h"
#include "ConstTranslation.h"
#include "HookUtil.h"
#include "InteriorCells.h"
#include "PortedConstFields.h"
#include "Runtime.h"
#include "Settings.h"
#include "TemplateNames.h"
#include "core/ConditionState.h"

#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>

namespace
{
	using Clock = std::chrono::steady_clock;

	struct Target
	{
		const DSD::Entry* full{ nullptr };
		const DSD::Entry* shortName{ nullptr };
	};

	struct Table
	{
		boost::unordered_flat_map<std::uint32_t, Target> targets;
	};

	// The timer lives until process exit. Neither it nor the hook should see a destroyed table.
	using PublishedTable = std::atomic<std::shared_ptr<const Table>>;
	auto& g_table = *new PublishedTable{};
	// atomic<shared_ptr> is not lock-free on MSVC. The copy hook only needs the immortal table's keys.
	constinit std::atomic<const Table*> g_hookTable{ nullptr };
	static_assert(decltype(g_hookTable)::is_always_lock_free);

	std::atomic<bool> g_active{ false };
	std::atomic<bool> g_queued{ false };
	std::atomic<bool> g_stopped{ false };

	// Persistent references whose base is a target (see RunTick). Guarded by g_candidatesLock: RunTick uses them, and
	// Suspend / OnPreLoadGame / OnGameLoaded drop them. OnPreLoadGame also stops the scan until OnGameLoaded.
	// Nothing here owns a reference: a candidate is used only while the form map still holds the same object under
	// its ID, so the main menu (where a new game sends no message before kNewGame) keeps no game alive.
	struct Candidate
	{
		std::uint32_t id;
		RE::TESObjectREFR* ref;
	};
	std::mutex g_candidatesLock;
	std::vector<Candidate> g_candidates;
	DSD::CandidateCacheState g_cache;
	DSD::CandidateCacheTotals g_totals;

	[[nodiscard]] std::string FormatTotals()
	{
		using enum DSD::CandidateCacheState::Reason;
		const auto& t = g_totals;
		return std::format("totals: kept {} of {}, refreshed load {} table {} 60 s {}, persistent-only matches {}",
			t.kept, t.ticks, t.refreshed[static_cast<int>(kLoad)], t.refreshed[static_cast<int>(kTable)],
			t.refreshed[static_cast<int>(kTimer)], t.persistentOnly);
	}

	void DropCandidates()
	{
		const std::scoped_lock lock{ g_candidatesLock };
		logger::info("ConditionScan: cache {}", FormatTotals());  // runs only on loads and data unloads
		g_candidates.clear();
		g_cache = {};
	}

	using Copies = boost::unordered_flat_map<std::uint32_t, std::uint32_t>;
	std::mutex g_copiesLock;
	Copies g_copies;

	// A store reload can reuse an entry's address. The retained table distinguishes those lifetimes.
	// An engaged original means the name holds the translation. Save loads do not reset this state.
	using StateKey = std::tuple<const Table*, const DSD::Entry*, std::uint32_t>;
	struct NameState
	{
		std::optional<std::string> original;
		RE::TESForm* base{ nullptr };  // used only while the form map still holds it under the key's ID
		bool shortName{ false };
	};
	boost::unordered_flat_map<StateKey, NameState> g_names;

	// One name of one base object, decided once per tick over all of its loaded references
	using NameKey = std::tuple<const DSD::Entry*, RE::TESForm*, bool>;  // entry, base, short name

	bool Apply(const Table& a_table, const DSD::Entry& a_entry, RE::TESForm* a_base, bool a_shortName, bool a_allowed)
	{
		const auto write = [&](const std::string& text) {
			if (a_shortName) {
				return PortedConstFields::WriteNpcShortName(a_base, 1, text) == PortedConstFields::Slot::kApplied;
			}
			bool changed = false;
			static_cast<void>(ConstTranslation::WriteOwnName(a_base, text, changed));
			return changed;
		};
		const StateKey key{ &a_table, &a_entry, a_base->GetFormID() };
		if (!a_allowed && !g_names.contains(key)) {
			return false;
		}
		auto& state = g_names[key];
		state.base = a_base;
		state.shortName = a_shortName;
		return DSD::ApplyConditionalName(state.original, a_allowed, a_entry.text, [&] {
			return a_shortName ? PortedConstFields::ReadNpcShortName(a_base) : ConstTranslation::ReadOwnName(a_base);
		}, write);
	}

	// No UpdateCrosshairs: the next crosshair text build sees the new name.
	// No pause check: there is no proven AE UI address; the tick costs only the measured microseconds.
	void RunTick()
	{
		try {
			const auto start = Clock::now();
			if (g_stopped.load()) {
				return;
			}
			static const bool codeOk = !DSD::IsAE() || HookUtil::CodeMatches(REL::ID(2192245).address(), AeHookBytes::kSpinLockLock, "BSSpinLock::lock");
			if (!codeOk) {
				g_stopped.store(true);
				logger::warn("ConditionScan: BSSpinLock::lock code check failed, scan stopped");
				return;
			}
			// TESObjectCELL::loadedData +0xD0 (docs/phaseF-conditions-proof.md fact 7): null for a cell that is not loaded.
			// Without the proof the scan still works, but walks every in-memory cell.
			static const bool cellLoadedOk = [] {
				const bool ok = !DSD::IsAE() || HookUtil::CodeMatches(REL::ID(2200242).address(), AeHookBytes::kCellGetEncounterZone, "TESObjectCELL::GetEncounterZone");
				if (!ok) {
					logger::warn("ConditionScan: cell loadedData code check failed; every in-memory cell is walked");
				}
				return ok;
			}();
			// Suspend drains this lock before the store can destroy the entries in the snapshot.
			const std::scoped_lock candidatesLock{ g_candidatesLock };
			const auto table = g_table.load();
			if (!table || table->targets.empty() || !g_active.load()) {  // a task queued before OnPreLoadGame
				return;
			}
			const auto copies = [] {
				const std::scoped_lock lock{ g_copiesLock };
				return g_copies;
			}();
			const auto handler = DSD::GetDataHandler();
			if (!handler) {
				return;
			}

			// Resolves a reference to its conditional target: own base form first, then the template source of a leveled copy
			const auto resolve = [&](RE::TESObjectREFR* a_ref, RE::TESForm*& a_base) -> const Target* {
				a_base = a_ref ? a_ref->GetObjectReference() : nullptr;
				if (!a_base) {
					return nullptr;
				}
				const auto id = a_base->GetFormID();
				auto it = table->targets.find(id);
				if (it == table->targets.end()) {
					const auto source = copies.find(id);
					if (source == copies.end()) {
						return nullptr;
					}
					it = table->targets.find(source->second);
				}
				return it != table->targets.end() ? &it->second : nullptr;
			};

			struct Match
			{
				RE::NiPointer<RE::TESObjectREFR> ref;
				RE::TESForm* base;
				Target target;
			};
			std::vector<Match> matches;
			boost::unordered_flat_set<const RE::TESObjectCELL*> seen;
#ifdef DSD_TRACE_PERSISTENT
			boost::unordered_flat_set<const RE::TESObjectREFR*> loadedRefs;  // every reference in a walked loaded cell
#endif
			std::size_t cells = 0;
			std::size_t skippedCells = 0;
			std::size_t refs = 0;
			std::size_t persistentRefs = 0;
			std::size_t matchedRefs = 0;
			std::size_t persistentOnly = 0;
			std::size_t writes = 0;
			// Actors with 3D are listed both by a loaded cell and by their persistent cell. Process each reference once.
			boost::unordered_flat_set<const RE::TESObjectREFR*> handled;
			const bool skipPlayer = !Settings::GetSingleton().enablePlayerRef;
			const auto player = skipPlayer ? DSD::GetPlayer() : nullptr;
			DSD::SharedNameDecisions<NameKey> decisions;
			const auto process = [&](const Match& a_match) {
				const auto ref = a_match.ref.get();
				if (skipPlayer && (ref == player || a_match.base->GetFormID() == 0x7)) {
					return;
				}
				if (!handled.insert(ref).second) {
					return;
				}
				++matchedRefs;
				for (const auto& [entry, shortName] : { std::pair{ a_match.target.full, false }, std::pair{ a_match.target.shortName, true } }) {
					if (const NameKey key{ entry, a_match.base, shortName }; entry && decisions.Undecided(key)) {
						decisions.Add(key, Conditions::Allows(*entry, ref));
					}
				}
			};

			// A reference with 3D sits in a loaded cell, so a cell without loadedData is skipped before its lock and its
			// references are touched (that walk was ~3 ms for ~110k references).
			const auto visit = [&](RE::TESObjectCELL* a_cell) {
				if (!a_cell) {
					return;
				}
				if (cellLoadedOk && !a_cell->loadedData) {
					++skippedCells;
					return;
				}
				if (!seen.insert(a_cell).second) {
					return;
				}
				matches.clear();
				{
					const RE::BSAutoLock<RE::BSSpinLock> lock{ a_cell->spinLock };
					if (a_cell->references.empty()) {
						return;
					}
					refs += a_cell->references.size();
					for (const auto& ref : a_cell->references) {
#ifdef DSD_TRACE_PERSISTENT
						loadedRefs.insert(ref.get());
#endif
						RE::TESForm* base = nullptr;
						if (const auto target = resolve(ref.get(), base); target && ref->loadedData) {
							matches.push_back({ ref, base, *target });
						}
					}
				}
				++cells;
				for (const auto& match : matches) {
					process(match);
				}
			};

			// Interior cells and exterior cells (loaded ones only), every tick
			for (const auto world : handler->GetFormArray<RE::TESWorldSpace>()) {
				if (world && world->persistentCell) {
					seen.insert(world->persistentCell);  // walked below through the cache, never as a loaded cell
				}
			}
			for (const auto cell : DSD::InteriorCells(handler->interiorCells)) {
				visit(cell);
			}
			for (const auto world : handler->GetFormArray<RE::TESWorldSpace>()) {
				if (!world) {
					continue;
				}
				for (const auto& entry : world->cellMap) {
					visit(entry.second);
				}
			}
			matches.clear();

			// Worldspace persistent cells (~60k references in all) also list persistent references with 3D that no loaded
			// cell lists: in the lab, 414 of 780 in SanctuaryExt (activators and statics). Their target references are
			// cached and walked again only on the events in DSD::CandidateCacheState.
			const auto now = Clock::now();
			const auto refreshReason = g_cache.RefreshReason(table.get(), now);
			g_totals.Count(refreshReason);
			if (refreshReason) {
				std::vector<Candidate> candidates;
				for (const auto world : handler->GetFormArray<RE::TESWorldSpace>()) {
					const auto cell = world ? world->persistentCell : nullptr;
					if (!cell) {
						continue;
					}
					const RE::BSAutoLock<RE::BSSpinLock> lock{ cell->spinLock };
					persistentRefs += cell->references.size();
					for (const auto& ref : cell->references) {
						RE::TESForm* base = nullptr;
						if (resolve(ref.get(), base)) {
							candidates.push_back({ static_cast<std::uint32_t>(ref->GetFormID()), ref.get() });
						}
					}
				}
				g_candidates.swap(candidates);
				g_cache = { table.get(), now };
			}
			for (const auto& candidate : g_candidates) {
				// Deleted, or its ID now names another object: skip it until the next refresh
				if (DSD::LookupFormByID(candidate.id) != static_cast<RE::TESForm*>(candidate.ref)) {
					continue;
				}
				const RE::NiPointer<RE::TESObjectREFR> ref{ candidate.ref };
				RE::TESForm* base = nullptr;
				if (const auto target = resolve(ref.get(), base); target && ref->loadedData) {
					const auto before = matchedRefs;
					process({ ref, base, *target });
					persistentOnly += matchedRefs != before;
				}
			}
			g_totals.persistentOnly += persistentOnly;
			boost::unordered_flat_set<StateKey> decided;
			decisions.ForEach([&](const NameKey& a_key, bool a_allowed) {
				const auto& [entry, base, shortName] = a_key;
				writes += Apply(*table, *entry, base, shortName, a_allowed);
				decided.insert({ table.get(), entry, base->GetFormID() });
			});
			// A name whose base has no loaded reference this tick: no reference allows it, so the original returns
			// (the next reference to load must not show a stale translation). State for a form that is gone, such as
			// an unloaded leveled copy, or for a name already showing its original, is dropped.
			std::vector<StateKey> idle;
			for (const auto& [key, state] : g_names) {
				if (std::get<0>(key) == table.get() && !decided.contains(key)) {
					idle.push_back(key);
				}
			}
			for (const auto& key : idle) {
				const auto& state = g_names.find(key)->second;
				if (state.original && DSD::LookupFormByID(std::get<2>(key)) == state.base) {
					writes += Apply(*table, *std::get<1>(key), state.base, state.shortName, false);
				}
				g_names.erase(key);
			}

			// Measured before the diagnostic block below, whose second traversal is not part of the scan
			const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
#ifdef DSD_TRACE_PERSISTENT
			// Diagnostic build only: does any persistent reference with 3D sit outside every walked loaded cell?
			{
				static std::size_t traceTick = 0;
				static int examples = 0;
				std::size_t missed = 0;  // target references with 3D outside loaded lists that this tick did not process
				std::size_t with3D = 0, outside = 0, outsideTargets = 0, actors = 0, outsideActors = 0;
				std::map<std::uint32_t, std::size_t> outsideByType;  // reference form type -> count, every outside ref
				for (const auto world : handler->GetFormArray<RE::TESWorldSpace>()) {
					const auto cell = world ? world->persistentCell : nullptr;
					if (!cell) {
						continue;
					}
					const RE::BSAutoLock<RE::BSSpinLock> lock{ cell->spinLock };
					for (const auto& ref : cell->references) {
						if (!ref || !ref->loadedData) {
							continue;
						}
						++with3D;
						const bool actor = ref->GetFormType() == RE::ENUM_FORM_ID::kACHR;
						actors += actor;
						if (loadedRefs.contains(ref.get())) {
							continue;
						}
						++outside;
						outsideActors += actor;
						++outsideByType[static_cast<std::uint32_t>(ref->GetFormType())];
						RE::TESForm* base = nullptr;
						const bool target = resolve(ref.get(), base) != nullptr;
						outsideTargets += target;
						if (target && !handled.contains(ref.get()) && !(skipPlayer && (ref.get() == player || base->GetFormID() == 0x7))) {
							++missed;
						}
						if (examples < 40) {
							++examples;
							const auto parent = ref->GetParentCell();
							logger::info("[Persistent] outside loaded lists: ref {:08X} base {:08X} type {:02X} target {} parent cell {:08X} (loaded {}) world {:08X}",
								static_cast<std::uint32_t>(ref->GetFormID()), base ? static_cast<std::uint32_t>(base->GetFormID()) : 0u,
								base ? static_cast<unsigned>(base->GetFormType()) : 0u, target,
								parent ? static_cast<std::uint32_t>(parent->GetFormID()) : 0u, parent && parent->loadedData != nullptr,
								static_cast<std::uint32_t>(world->GetFormID()));
						}
					}
				}
				// walked is 0 on a tick that kept the cache; cached is the candidate count checked instead
				const auto observer = DSD::GetPlayer();
				const auto here = observer ? observer->GetParentCell() : nullptr;
				logger::info("[Survey] cell={:08X} outside={} targets={} actors={} missed={} cached={} walked={} scan_us={}",
					here ? static_cast<std::uint32_t>(here->GetFormID()) : 0u, outside, outsideTargets, outsideActors,
					missed, g_candidates.size(), persistentRefs, us);
				std::string types;
				for (const auto& [type, count] : outsideByType) {
					types += std::format(" {:02X}:{}", type, count);
				}
				logger::info("[Persistent] tick {}: loaded-cell refs {} | persistent refs with 3D {} (actors {}) | outside loaded lists {} (targets {}, actors {}) | outside by ref type{}",
					++traceTick, loadedRefs.size(), with3D, actors, outside, outsideTargets, outsideActors, types);
			}
#endif

			static std::size_t tick = 0;
			++tick;
			// Every refresh is logged (at most one a minute besides loads), so the totals on the last line cover the session.
			if (tick <= 3 || tick % 60 == 0 || refreshReason) {
				logger::info("ConditionScan: tick {}: cells walked {} skipped {} | refs {} | persistent cache {} ({} refs walked, {} candidates) | matched refs {} (persistent only {}) writes {} us {} | {}",
					tick, cells, skippedCells, refs, refreshReason ? DSD::ReasonName(*refreshReason) : "kept", persistentRefs, g_candidates.size(),
					matchedRefs, persistentOnly, writes, us, FormatTotals());
			}
			static bool warned = false;
			if (us > 2000 && !std::exchange(warned, true)) {
				logger::warn("ConditionScan: tick {} exceeded 2000 us ({} us)", tick, us);
			}
		} catch (const std::exception& e) {
			logger::error("ConditionScan: tick stopped by exception: {}", e.what());
		} catch (...) {
			logger::error("ConditionScan: tick stopped by unknown exception");
		}
	}

	void TimerLoop(float a_interval)
	{
		const auto interval = std::chrono::duration<float>{ a_interval };
		while (!g_stopped.load()) {
			std::this_thread::sleep_until(Clock::now() + interval);
			const auto table = g_table.load();
			if (g_stopped.load() || !table || table->targets.empty() || !g_active.load() || g_queued.exchange(true)) {
				continue;
			}
			const auto tasks = F4SE::GetTaskInterface();
			if (!tasks) {
				logger::warn("ConditionScan: F4SE task interface is unavailable, scan stopped");
				return;
			}
			try {
				tasks->AddTask([] {
					RunTick();
					g_queued.store(false);
				});
			} catch (const std::exception& e) {
				g_queued.store(false);
				logger::error("ConditionScan: could not queue task, scan stopped: {}", e.what());
				return;
			}
		}
	}
}

namespace ConditionScan
{
	void Rebuild(const DSD::TranslationStore& a_store)
	{
		const auto interval = Settings::GetSingleton().updateInterval;
		if (interval <= 0.0f) {
			Suspend();
			logger::info("ConditionScan: fUpdateInterval <= 0, scan off");
			return;
		}

		auto table = std::make_unique<Table>();
		std::size_t templateEntries = 0;
		using enum RE::ENUM_FORM_ID;
		constexpr std::array fullTypes{
			std::pair{ DSD::TypeOf("NPC_ FULL"), kNPC_ },
			std::pair{ DSD::TypeOf("ACTI FULL"), kACTI },
			std::pair{ DSD::TypeOf("FLOR FULL"), kFLOR },
		};
		for (const auto& [type, formType] : fullTypes) {
			a_store.ForEachConditional(type, [&](std::uint32_t a_id, std::uint32_t a_index, const DSD::Entry& a_entry) {
				const auto form = DSD::LookupFormByID(a_id);
				if (!form || form->GetFormType() != formType) {
					return;
				}
				const auto own = TemplateNames::OwnNameIndex(form);
				if (a_index != 0 && a_index != own) {
					++templateEntries;
					return;
				}
				auto& full = table->targets[a_id].full;
				if (!full || a_index == own) {
					full = &a_entry;
				}
			});
		}
		if (templateEntries) {
			logger::warn("Conditions: {} template-name entries (FULL index > 1) have conditions; they never apply", templateEntries);
		}
		a_store.ForEachConditional(DSD::TypeOf("NPC_ SHRT"), [&](std::uint32_t a_id, std::uint32_t a_index, const DSD::Entry& a_entry) {
			if (a_index <= 1) {
				const auto form = DSD::LookupFormByID(a_id);
				if (form && form->GetFormType() == kNPC_) {
					auto& shortName = table->targets[a_id].shortName;
					if (!shortName || a_index == 1) {
						shortName = &a_entry;
					}
				}
			}
		});
		if (table->targets.empty()) {
			Suspend();
			logger::info("ConditionScan: no conditional names, scan off");
			return;
		}

		const auto seconds = std::max(0.1f, interval);
		// Intentionally retain old tables, even after publication changes, for in-flight copy hooks.
		const std::shared_ptr<const Table> published{ table.release(), [](const Table*) {} };
		g_table.store(published);
		g_hookTable.store(published.get());
		logger::info("ConditionScan: {} forms with conditional names; scan every {} s", published->targets.size(), seconds);
		[[maybe_unused]] static const auto timer = new std::jthread(TimerLoop, seconds);
	}

	void Suspend()
	{
		{
			const std::scoped_lock lock{ g_copiesLock };
			g_hookTable.store(nullptr);
			g_table.store(nullptr);
			g_copies.clear();  // Temporary form IDs can be reused after game data is reloaded.
		}
		DropCandidates();
	}

	void OnPreLoadGame()
	{
		g_active.store(false);
		logger::info("ConditionScan: save load starting; scan paused");
		DropCandidates();
	}

	void OnGameLoaded()
	{
		DropCandidates();
		g_active.store(true);
	}

	void NoteNameCopy(RE::TESFullName* a_destination, const RE::TESForm* a_source)
	{
		const auto table = g_hookTable.load();
		if (!table) {
			return;
		}
		const auto sourceID = a_source->GetFormID();
		if (!table->targets.contains(sourceID)) {
			return;
		}
		if (const auto destination = ConstTranslation::NpcFromFullName(a_destination)) {
			const std::scoped_lock lock{ g_copiesLock };
			if (g_hookTable.load() == table) {
				g_copies.insert_or_assign(destination->GetFormID(), sourceID);
			}
		}
	}
}
