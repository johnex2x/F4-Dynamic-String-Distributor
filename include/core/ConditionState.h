#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace DSD
{
	// One atomic snapshot for both crosshair hooks. A denied look cannot borrow another
	// reference's permission, even when both references share a base and millisecond.
	struct PromptLook
	{
		std::uint32_t base{};
		std::uint32_t timeAndPermission{};
		static constexpr std::uint32_t kAllowed = 0x80000000u;

		constexpr PromptLook(std::uint32_t a_base, std::uint32_t a_tick, bool a_allowed) :
			base(a_base), timeAndPermission((a_tick & ~kAllowed) | (a_allowed ? kAllowed : 0)) {}

		[[nodiscard]] constexpr std::uint32_t Age(std::uint32_t a_now) const { return (a_now - timeAndPermission) & ~kAllowed; }
		[[nodiscard]] constexpr bool Allowed() const { return (timeAndPermission & kAllowed) != 0; }
		[[nodiscard]] constexpr bool MayReplace(std::uint32_t a_now, bool a_conditional) const
		{
			return base != 0 && Age(a_now) <= 1000 && (!a_conditional || Allowed());
		}
		bool operator==(const PromptLook&) const = default;
	};

	// Whether ShowRollover may put the translated prompt over a_look, the look it loaded before acquiring the table.
	// For a conditional prompt, a_reread loads the published look again after that: a reload clears the look before it
	// publishes a new table, and another GetActivateText may have replaced it. Only the same look, still allowed, counts.
	template <class Reread>
	[[nodiscard]] bool PromptMayShow(PromptLook a_look, std::uint32_t a_now, bool a_conditional, Reread a_reread)
	{
		return a_look.MayReplace(a_now, a_conditional) && (!a_conditional || a_reread() == a_look);
	}

	// Refreshes only on events that can change which persistent references resolve to a target.
	// Reference counts are not one: persistent actors move between cells all the time (lab: ±1-3 per second),
	// and a moved reference is the same cached object. Leveled copies are not one either: they name actors, and
	// every actor with 3D is also listed by a loaded cell (lab diagnostic 2026-12-16: 0 of 13-14 outside; the 414
	// persistent-only references were all REFR). A reference placed at runtime sits in a loaded cell too (lab: found
	// in one tick); one that only a persistent cell lists and that appears after the walk waits for the 60 s refresh.
	struct CandidateCacheState
	{
		using Clock = std::chrono::steady_clock;
		enum class Reason { kLoad, kTable, kTimer };
		const void* table{};
		Clock::time_point refreshed{};

		[[nodiscard]] std::optional<Reason> RefreshReason(const void* a_table, Clock::time_point a_now) const
		{
			if (!table) return Reason::kLoad;
			if (table != a_table) return Reason::kTable;
			if (a_now - refreshed >= std::chrono::seconds{ 60 }) return Reason::kTimer;
			return std::nullopt;
		}
	};

	[[nodiscard]] constexpr const char* ReasonName(CandidateCacheState::Reason a_reason)
	{
		using enum CandidateCacheState::Reason;
		switch (a_reason) {
		case kLoad: return "load";
		case kTable: return "table";
		case kTimer: return "60 s";
		}
		return "?";
	}

	// Cumulative since process start, never reset: each logged line covers every tick before it.
	struct CandidateCacheTotals
	{
		std::uint64_t ticks{};
		std::uint64_t kept{};
		std::uint64_t refreshed[3]{};        // indexed by Reason
		std::uint64_t persistentOnly{};      // matches that no loaded cell listed, so only the cache found them

		void Count(std::optional<CandidateCacheState::Reason> a_reason)
		{
			++ticks;
			if (a_reason) {
				++refreshed[static_cast<int>(*a_reason)];
			} else {
				++kept;
			}
		}
	};

	// A name lives on the base object, which every reference of it shares. One scan collects a single decision per
	// name: it shows the translation while the condition holds for any loaded reference, whatever the walk order.
	template <class Key>
	class SharedNameDecisions
	{
	public:
		// False once a reference has allowed the name: the remaining references cannot change the decision.
		[[nodiscard]] bool Undecided(const Key& a_key) const
		{
			const auto it = _allowed.find(a_key);
			return it == _allowed.end() || !it->second;
		}

		void Add(const Key& a_key, bool a_allowed) { _allowed[a_key] |= a_allowed; }

		template <class F>
		void ForEach(F a_func) const
		{
			for (const auto& [key, allowed] : _allowed) a_func(key, allowed);
		}

	private:
		std::map<Key, bool> _allowed;
	};

	// Save the original once per true interval. Never replace it with the translation.
	template <class Read, class Write>
	bool ApplyConditionalName(std::optional<std::string>& a_original, bool a_allowed,
		const std::string& a_text, Read a_read, Write a_write)
	{
		if (a_allowed) {
			if (!a_original) a_original = a_read();
			return a_original && a_write(a_text);
		}
		if (!a_original) return false;
		const bool changed = a_write(*a_original);
		a_original.reset();
		return changed;
	}

	// The saved original of one conditional name, kept per form ID. The game can give a freed ID to a new object
	// (a leveled copy created after the old one was deleted), so an original saved for another object is dropped
	// instead of being written onto this one.
	template <class Object>
	struct ConditionalName
	{
		std::optional<std::string> original;  // engaged while the name holds the translation
		Object object{};

		template <class Read, class Write>
		bool Apply(Object a_object, bool a_allowed, const std::string& a_text, Read a_read, Write a_write)
		{
			if (object != a_object) {
				original.reset();
				object = a_object;
			}
			return ApplyConditionalName(original, a_allowed, a_text, a_read, a_write);
		}
	};
}
