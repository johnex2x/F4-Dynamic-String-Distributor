#pragma once

namespace DSD { class TranslationStore; }
namespace RE { class TESForm; class TESFullName; }

namespace ConditionScan
{
	void Rebuild(const DSD::TranslationStore& a_store);
	void Suspend();  // Game data is unloading; the store will invalidate its entries on reload.
	void OnPreLoadGame();  // A save load is about to replace the world: release its references, pause the scan.
	void OnGameLoaded();
	void NoteNameCopy(RE::TESFullName* a_destination, const RE::TESForm* a_source);
}
