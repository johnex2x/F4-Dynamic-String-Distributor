// Local test driver, not part of DSD. Run only via tools/game/run.py.
#include "F4SE/F4SE.h"
#include "RE/Fallout.h"
#include <Windows.h>
#include <DbgHelp.h>
#include <atomic>
#include <filesystem>
#include <optional>
#include <chrono>
#include <fstream>
#include <thread>
#include "Plugin.h"
namespace logger = F4SE::log;
using namespace std::literals;
#include "Runtime.h"

namespace
{
	using namespace std::chrono_literals;
	using Clock = std::chrono::steady_clock;
	namespace log = F4SE::log;
	std::string token;
	std::string mode;
	std::atomic_uint loaded{}, saved{};
	std::atomic_bool running{}, queued{}, done{};
	std::atomic_bool watching{};

	namespace GFx = RE::Scaleform::GFx;
	using Value = GFx::Value;
	// See docs/phaseD-dialogue-options.md. The fork's GetMember ID is absent on AE.
	bool Read(const Value& obj, const char* name, Value& out)
	{
		if (!obj.IsObject()) return false;
		using Interface = Value::ObjectInterface;
		Interface* iface{};
		void* data{};
		static_assert(sizeof(Value) == 0x20);
		std::memcpy(&iface, &obj, sizeof(iface));
		std::memcpy(&data, reinterpret_cast<const char*>(&obj) + 0x10, sizeof(data));
		static const REL::Relocation<bool(Interface*, void*, const char*, Value*, bool)> get{ REL::RelocationID(1517430, 4494126) };
		return iface && data && get(iface, data, name, &out, obj.IsDisplayObject());
	}

	// Walk the actual AS3 display list on its own frame callback. Never retain a movie or a child.
	class FrameReader final : public GFx::FunctionHandler
	{
	public:
		static void* operator new(std::size_t size) { return ::operator new(size); }
		static void operator delete(void* p) noexcept { ::operator delete(p); }
		static void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
		void Call(const Params& args) override
		{
			if (!watching || !args.argCount || !args.args || Clock::now() < next) return;
			next = Clock::now() + 400ms;
			Value root;
			if (!Read(args.args[0], "currentTarget", root)) return;
			std::string fields;
			int budget = 600;
			bool truncated = false;
			Walk(root, "", 0, fields, budget, truncated);
			// run.py rejects a truncated walk: a label past a limit would be missing from the check
			log::info("MENU {} nodes={} truncated={}{}", token, 600 - std::max(budget, 0), truncated ? 1 : 0, fields);
		}
	private:
		Clock::time_point next{};
		static void Walk(Value& node, std::string path, int depth, std::string& fields, int& budget, bool& truncated)
		{
			if (!node.IsDisplayObject()) return;
			if (depth > 20 || --budget < 0) {
				truncated = true;
				return;
			}
			Value name, visible, alpha, text, count;
			if (!Read(node, "visible", visible) || !visible.IsBoolean() || !visible.GetBoolean()) return;
			if (!Read(node, "alpha", alpha) || !alpha.IsNumber() || !(alpha.GetNumber() > 0)) return;
			if (Read(node, "name", name) && name.IsString()) path += name.GetString();
			if (Read(node, "text", text) && text.IsString() && *text.GetString())
				fields += std::format(" | {}={}", path, text.GetString());
			if (!Read(node, "numChildren", count)) return;
			const auto n = count.IsInt() ? count.GetInt() : count.IsUInt() ? static_cast<int>(count.GetUInt()) :
				count.IsNumber() ? static_cast<int>(count.GetNumber()) : 0;
			if (n > 128) truncated = true;
			for (int i = 0; i < n && i < 128; ++i) {
				if (budget <= 0) {
					truncated = true;
					break;
				}
				Value index(i), child;
				if (node.Invoke("getChildAt", &child, &index, 1))
					Walk(child, path + std::format("/{}:", i), depth + 1, fields, budget, truncated);
			}
		}
	};

	bool F4SEAPI ObserveMenu(GFx::Movie* movie, Value*)
	{
		Value url, menu, callback;
		if (!movie || !movie->GetVariable(&url, "root.loaderInfo.url") || !url.IsString() ||
		    std::strcmp(url.GetString(), "Interface/DialogueMenu.swf") != 0) return true;
		// The XDI list and the vanilla wheel are siblings in the dialogue movie.
		if (!movie->GetVariable(&menu, mode == "xdi" ? "root" : "root.Menu_mc") || !menu.IsDisplayObject()) return false;
		movie->CreateFunction(&callback, new FrameReader());
		const std::array<Value, 2> args{ Value("enterFrame"), callback };
		const auto ok = menu.Invoke("addEventListener", args);
		log::info("MENU listener {}", ok);
		return ok;
	}

	// The observer reads the actual fields. It never links the translation store.
	std::string Name(std::uint32_t id)
	{
		auto* form = DSD::LookupFormByID(id);
		auto* field = form ? form->As<RE::TESFullName>() : nullptr;
		if (!field) return {};
		auto value = static_cast<std::string_view>(field->fullName);
		if (value.starts_with("<ID=") && value.size() >= 13) value.remove_prefix(13);
		if (value.ends_with('\0')) value.remove_suffix(1);
		return std::string(value);
	}

	std::string ToHex(std::string_view a_text)
	{
		std::string hex;
		for (const auto c : a_text) hex += std::format("{:02X}", static_cast<unsigned char>(c));
		return hex;
	}

	// TESNPC::shortName as stored, localization prefix and NUL included, in hex so the log keeps every byte
	std::string ShortRaw(std::uint32_t id)
	{
		auto* form = DSD::LookupFormByID(id);
		auto* npc = form ? form->As<RE::TESNPC>() : nullptr;
		return npc ? ToHex(npc->shortName) : std::string{};
	}

	// The short name as shown: behind any localization prefix
	std::string ShortName(std::uint32_t id)
	{
		auto* form = DSD::LookupFormByID(id);
		auto* npc = form ? form->As<RE::TESNPC>() : nullptr;
		if (!npc) return {};
		auto value = static_cast<std::string_view>(npc->shortName);
		if (value.starts_with("<ID=") && value.size() >= 13) value.remove_prefix(13);
		if (value.ends_with('\0')) value.remove_suffix(1);
		return std::string(value);
	}

	// Distance from the player to a reference, or -1 when it is not found
	float DistanceTo(std::uint32_t id)
	{
		auto* form = DSD::LookupFormByID(id);
		auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
		const auto player = DSD::GetPlayer();
		if (!ref || !player) return -1.0f;
		const auto a = ref->GetPosition(), b = player->GetPosition();
		return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
	}

	void Command(const std::string& text)
	{
		log::info("COMMAND {}", text);
		RE::Console::ExecuteCommand(text.c_str());
	}

	// crash: the wheel route, but quit while the dialogue is still open.
	// crash-nodsd: the same with DSD not installed (control arm).
	[[nodiscard]] bool CrashMode() { return mode == "crash" || mode == "crash-nodsd"; }
	[[nodiscard]] bool NoDsd() { return mode == "crash-nodsd"; }

	// ---- Fault recorder, armed just before qqq ----
	// The handler can run during process teardown after this DLL's CRT is gone:
	// Win32 calls and fixed static buffers only.
	wchar_t faultText[MAX_PATH]{};
	wchar_t faultDump[MAX_PATH]{};
	std::atomic_int faults{ -1 };  // -1 = not armed
	char faultBlocks[4][16384]{};

	char* Copy(char* a_out, const char* a_text)
	{
		while (*a_text) *a_out++ = *a_text++;
		*a_out = 0;
		return a_out;
	}

	char* Hex(char* a_out, std::uint64_t a_value)
	{
		char digits[16];
		int n = 0;
		do {
			digits[n++] = "0123456789ABCDEF"[a_value & 15];
			a_value >>= 4;
		} while (a_value);
		*a_out++ = '0';
		*a_out++ = 'x';
		while (n) *a_out++ = digits[--n];
		*a_out = 0;
		return a_out;
	}

	// "module+0xOFFSET", or the raw address when no module owns it
	char* Where(char* a_out, const void* a_address)
	{
		HMODULE module = nullptr;
		char path[MAX_PATH]{};
		const auto address = reinterpret_cast<std::uint64_t>(a_address);
		if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(a_address), &module) &&
			::GetModuleFileNameA(module, path, MAX_PATH)) {
			const char* name = path;
			for (const char* p = path; *p; ++p) {
				if (*p == '\\' || *p == '/') name = p + 1;
			}
			a_out = Copy(a_out, name);
			*a_out++ = '+';
			return Hex(a_out, address - reinterpret_cast<std::uint64_t>(module));
		}
		return Hex(a_out, address);
	}

	void AppendFault(const char* a_text)
	{
		const auto file = ::CreateFileW(faultText, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) return;
		DWORD written = 0;
		::WriteFile(file, a_text, static_cast<DWORD>(::lstrlenA(a_text)), &written, nullptr);
		::FlushFileBuffers(file);
		::CloseHandle(file);
	}

	LONG CALLBACK OnException(EXCEPTION_POINTERS* a_info)
	{
		if (!a_info || !a_info->ExceptionRecord || a_info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || faults.load() < 0) {
			return EXCEPTION_CONTINUE_SEARCH;
		}
		const int index = faults.fetch_add(1);
		if (index < 0 || index >= 4) return EXCEPTION_CONTINUE_SEARCH;

		const auto record = a_info->ExceptionRecord;
		char* p = faultBlocks[index];
		p = Copy(p, "FAULT ");
		p = Hex(p, static_cast<std::uint64_t>(index));
		p = Copy(p, " thread ");
		p = Hex(p, ::GetCurrentThreadId());
		p = Copy(p, " code ");
		p = Hex(p, record->ExceptionCode);
		p = Copy(p, " at ");
		p = Where(p, record->ExceptionAddress);
		if (record->NumberParameters >= 2) {
			const auto kind = record->ExceptionInformation[0];
			p = Copy(p, kind == 0 ? " read " : kind == 1 ? " write " : kind == 8 ? " execute " : " access ");
			p = Hex(p, record->ExceptionInformation[1]);
		}
		p = Copy(p, "\r\n");
		void* frames[48];
		const auto count = ::RtlCaptureStackBackTrace(0, 48, frames, nullptr);
		for (USHORT i = 0; i < count; ++i) {
			p = Copy(p, "  ");
			p = Where(p, frames[i]);
			p = Copy(p, "\r\n");
		}
		// Record the location first: a dump during teardown might not finish.
		AppendFault(faultBlocks[index]);

		if (index == 0) {
			const auto file = ::CreateFileW(faultDump, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file != INVALID_HANDLE_VALUE) {
				MINIDUMP_EXCEPTION_INFORMATION info{ ::GetCurrentThreadId(), a_info, FALSE };
				const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory);
				const bool ok = ::MiniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), file, type, &info, nullptr, nullptr);
				::CloseHandle(file);
				AppendFault(ok ? "  dump written\r\n" : "  dump failed\r\n");
			}
		}
		return EXCEPTION_CONTINUE_SEARCH;
	}

	void ArmFaultRecorder()
	{
		const auto dir = F4SE::log::log_directory();
		if (!dir) return;
		const auto text = (*dir / "DSDGameProbe.fault.txt").wstring();
		const auto dump = (*dir / "DSDGameProbe.dmp").wstring();
		if (text.size() >= MAX_PATH || dump.size() >= MAX_PATH) return;
		std::error_code ec;
		std::filesystem::remove(text, ec);
		std::filesystem::remove(dump, ec);
		::wcscpy_s(faultText, text.c_str());
		::wcscpy_s(faultDump, dump.c_str());
		static const auto handler = ::AddVectoredExceptionHandler(1, OnException);
		if (!handler) return;
		faults.store(0);
		log::info("ARMED_FAULT_RECORDER");
	}

	void Finish(const char* result)
	{
		done = true;
		log::info("RESULT {} {}", token, result);
		ArmFaultRecorder();
		spdlog::default_logger()->flush();
		Command("qqq");
	}

	enum class Step { menu, room, spawn, save, load, indoors, outside, restore, reload, check, travel, talk, options, leave, diner, market, face, shared };
	void Tick()
	{
		static Step step = Step::menu;
		static auto since = Clock::now();
		static std::uint32_t room{};
		static std::string original;
		static std::string shortBase;  // kShort's short name before any write, in hex
		static std::string sharedOriginal;
		static bool shortLogged = false;
		static unsigned loads{};
		constexpr std::uint32_t kShort = 0x15384F;  // Calvin Whitaker: friendly, a SHRT short name, no template (no leveled copy)
		constexpr std::uint32_t kShared = 0x1DE6FB;
		const auto elapsed = Clock::now() - since;
		auto next = [&](Step state) {
			step = state;
			since = Clock::now();
			log::info("STEP {}", static_cast<int>(state));
		};
		if (elapsed > 55s) return Finish("TIMEOUT");
		if (!NoDsd() && (step != Step::menu || elapsed >= 10s)) {
			if (Name(0x7) == "Blocked-" + token) return Finish("PLAYER_OVERWRITTEN");
		}
		if (step == Step::menu) {
			if (elapsed < 10s) return;
			const auto cap = Name(0xF);
			original = Name(0x179FF);
			shortBase = ShortRaw(kShort);
			log::info("BASE cap={} npc={} player={}", cap, original, Name(0x7));
			log::info("SHORT base raw={}", shortBase);
			if (!DSD::LookupFormByID(0x7)) return Finish("MISSING_PLAYER");
			if (NoDsd()) {
				if (cap == "DSD-" + token) return Finish("DSD_PRESENT");
				if (original.empty()) return Finish("BAD_FIXTURE");
			} else if (cap != "DSD-" + token || original.empty() || original == "Inside-" + token) {
				return Finish("BAD_FIXTURE");
			}
			next(Step::room);
			Command("coc QASmoke");
			return;
		}
		if (step == Step::save) {
			if (!saved || elapsed < 4s) return;
			loads = loaded;
			next(Step::load);
			Command("load DSD" + token);
			return;
		}
		if (step == Step::load || step == Step::reload) {
			if (loaded <= loads) return;
			next(step == Step::load ? Step::indoors : Step::check);
			return;
		}
		if (elapsed < 4s) return;
		const auto player = DSD::GetPlayer();
		const auto cell = player ? player->GetParentCell() : nullptr;
		if (!cell || !cell->loadedData) return;
		const auto id = static_cast<std::uint32_t>(cell->GetFormID());
		const auto inside = cell->IsInterior();
		if (!mode.empty() && mode != "survey") {
			if (step == Step::room && inside) {
				room = id;
				next(Step::travel);
				Command("player.moveto 2cdb");
			} else if (step == Step::travel && id != room && elapsed > 8s) {
				log::info("MARKET cell={:08X} interior={}", id, inside);
				if (!CrashMode()) {
					auto* form = DSD::LookupFormByID(0x2CDB);
					auto* npc = form ? form->As<RE::TESObjectREFR>() : nullptr;
					if (!npc) return Finish("NO_VENDOR");
					// moveto alone can leave a populated but transparent wheel behind the player.
					const auto yaw = npc->data.angle.z;
					const auto pos = npc->GetPosition();
					log::info("VENDOR {} {} {} yaw={}", pos.x, pos.y, pos.z, yaw);
					Command(std::format("player.setpos x {:.2f}", pos.x + 145 * std::sin(yaw)));
					Command(std::format("player.setpos y {:.2f}", pos.y + 145 * std::cos(yaw)));
					Command(std::format("player.setangle z {:.2f}", std::fmod(540 + yaw * 57.29578, 360.)));
					Command("player.setangle x 0");
					next(Step::face);
					return;
				}
				next(Step::talk);
				Command("2cdb.activate player");
			} else if (step == Step::face) {
				const auto pos = player->GetPosition();
				log::info("PLAYER {} {} {} yaw={}", pos.x, pos.y, pos.z, player->data.angle.z);
				next(Step::talk);
				watching = true;
				Command("2cdb.activate player");
			} else if (step == Step::leave) {
				if (inside && id == room && !player->GetCurrentScene() && elapsed > 8s) Finish("SCENE");
			} else if (step == Step::talk || step == Step::options) {
				const auto scene = player->GetCurrentScene();
				const auto sid = scene ? static_cast<std::uint32_t>(scene->GetFormID()) : 0u;
				log::info("SCENE {:08X} phase={}", sid, scene ? scene->currentActivePhase : 0);
				if (step == Step::talk && sid == 0x17C71) next(Step::options);
				else if (step == Step::options && elapsed > 8s) {
					if (CrashMode()) return Finish(sid == 0x17C71 ? "QUIT_IN_DIALOGUE" : "SCENE_ENDED");
					next(Step::leave);
					watching = false;
					Command("coc QASmoke");
				}
				else if (step == Step::talk && elapsed > 20s) Finish("NO_SCENE");
			}
			return;
		}
		const auto name = Name(0x179FF);
		log::info("OBS {} cell={:08X} interior={} npc={} cap={}", static_cast<int>(step), id, inside, name, Name(0xF));
		switch (step) {
		case Step::room:
			if (!inside) return;
			room = id;
			next(Step::spawn);
			Command("player.placeatme 179FF 1");
			Command(std::format("player.placeatme {:X} 1", kShort));
			break;
		case Step::spawn:
			if (!inside || id != room) return;
			next(Step::save);
			Command("save DSD" + token);
			break;
		case Step::indoors:
			if (id != room || !inside || name != "Inside-" + token || ShortName(kShort) != "Short-" + token) return;
			log::info("SHORT translated raw={}", ShortRaw(kShort));
			next(Step::outside);
			Command("coc SanctuaryExt");
			break;
		case Step::outside: {
			if (inside || id == room) return;
			// Sanctuary activator 23AD18: its references with 3D are listed only by the Commonwealth persistent
			// cell (lab diagnostic), so only the persistent cache can rename it. Stay 20 s to sample cache reuse.
			static std::optional<Clock::time_point> outdoors;
			static std::optional<Clock::time_point> placed;
			static bool renamed = false;
			static bool placedRenamed = false;
			if (!outdoors) {
				outdoors = Clock::now();
				log::info("OUTDOORS cell={:08X} activator={} placed={}", id, Name(0x23AD18), Name(0x1DE6F6));
			}
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *outdoors).count();
			if (!renamed && Name(0x23AD18) == "Outside-" + token) {
				renamed = true;
				log::info("ACTIVATOR renamed {} ms after arrival", ms);
			}
			// A target created after the cache was filled: Faneuil Hall sign 1DE6F6 has no reference near Sanctuary,
			// so only the new reference can rename its base. Place it once the cache has been kept a few ticks.
			if (!placed && ms >= 6000) {
				if (Name(0x1DE6F6) == "Placed-" + token) return Finish("PLACED_BASE_ALREADY_RENAMED");
				placed = Clock::now();
				Command("player.placeatme 1DE6F6 1");
			}
			if (placed && !placedRenamed && Name(0x1DE6F6) == "Placed-" + token) {
				placedRenamed = true;
				log::info("PLACED renamed {} ms after placement", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *placed).count());
			}
			if (ms < 20000) return;
			if (!renamed) return Finish("ACTIVATOR_NOT_RENAMED");
			if (!placedRenamed) return Finish("PLACED_NOT_RENAMED");
			next(Step::shared);
			break;
		}
		case Step::shared: {
			// Two references of one base (Old State House sign 1DE6FB, only placed here) share its name, while their
			// condition (Self GetDistance PlayerRef < 600) differs. The name must follow "any reference allows it",
			// whichever reference the scan reaches last: near one second, near one first, then neither. The last phase
			// brings one near again; Step::check then expects the original once no reference is loaded at all.
			static int phase = 0;
			static auto phaseStart = Clock::now();
			static std::array<std::uint32_t, 2> refs{};
			static float px{};
			static unsigned ok = 0, samples = 0;
			const auto translated = "Shared-" + token;
			const auto inPhase = Clock::now() - phaseStart;
			const auto moveX = [](std::uint32_t a_ref, float a_x) { Command(std::format("{:08X}.setpos x {:.1f}", a_ref, a_x)); };
			const auto begin = [&](int a_phase) {
				phase = a_phase;
				phaseStart = Clock::now();
				ok = samples = 0;
			};
			// Each check phase waits 3 s for the scan (fUpdateInterval 1), then samples for 5 s
			const auto check = [&](const std::string& a_expected, const char* a_label) {
				if (inPhase < 3s) return false;
				++samples;
				ok += Name(kShared) == a_expected;
				if (inPhase < 8s) return false;
				// Read back where the references actually are: the setpos commands alone prove nothing
				log::info("SHARED phase={} {} ok={} of {} dist={:.0f},{:.0f}", phase, a_label, ok, samples, DistanceTo(refs[0]), DistanceTo(refs[1]));
				return true;
			};
			if (phase == 0) {
				sharedOriginal = Name(kShared);
				if (sharedOriginal.empty() || sharedOriginal == translated) return Finish("SHARED_BAD_BASE");
				px = player->GetPosition().x;
				Command(std::format("player.placeatme {:X} 2", kShared));
				begin(1);
			} else if (phase == 1) {
				if (inPhase < 2s) return;
				std::vector<std::uint32_t> found;
				{
					const RE::BSAutoLock<RE::BSSpinLock> lock{ cell->spinLock };
					for (const auto& ref : cell->references) {
						const auto base = ref ? ref->GetObjectReference() : nullptr;
						if (base && base->GetFormID() == kShared && ref->loadedData) found.push_back(static_cast<std::uint32_t>(ref->GetFormID()));
					}
				}
				if (found.size() != 2) return Finish("SHARED_NOT_PLACED");
				refs = { found[0], found[1] };
				log::info("SHARED refs {:08X} {:08X} base {:08X} original={}", refs[0], refs[1], kShared, sharedOriginal);
				moveX(refs[0], px + 2000.0f);  // first far, second near
				begin(2);
			} else if (phase == 2) {
				if (!check(translated, "near=second")) return;
				if (ok != samples) return Finish("SHARED_NEAR_SECOND_NOT_TRANSLATED");
				moveX(refs[0], px);  // first near, second far
				moveX(refs[1], px + 2000.0f);
				begin(3);
			} else if (phase == 3) {
				if (!check(translated, "near=first")) return;
				if (ok != samples) return Finish("SHARED_NEAR_FIRST_NOT_TRANSLATED");
				moveX(refs[0], px + 2000.0f);  // both far
				begin(4);
			} else if (phase == 4) {
				if (!check(sharedOriginal, "near=none")) return;
				if (ok != samples) return Finish("SHARED_NOT_RESTORED");
				moveX(refs[0], px);  // first near again, so the name holds the translation when both unload
				begin(5);
			} else if (phase == 5) {
				if (!check(translated, "near=again")) return;
				if (ok != samples) return Finish("SHARED_NEAR_AGAIN_NOT_TRANSLATED");
				next(Step::restore);
				Command("player.placeatme 179FF 1");
				Command(std::format("player.placeatme {:X} 1", kShort));
			}
			break;
		}
		case Step::restore:
			if (inside || name != original) return;
			// The restored short name must be the stored bytes from before any write, prefix included
			if (const auto raw = ShortRaw(kShort); raw != shortBase) {
				if (elapsed < 12s) return;
				log::info("SHORT restored raw={}", raw);
				return Finish("SHORT_NOT_RESTORED");
			}
			if (!std::exchange(shortLogged, true)) log::info("SHORT restored raw={}", shortBase);
			if (mode == "survey") {
				log::info("SITE Sanctuary {:08X}", id);
				next(Step::diner);
				Command("player.moveto 106a00");
				break;
			}
			[[fallthrough]];
		case Step::diner:
		case Step::market:
			if (mode == "survey") {
				if (inside || elapsed < 6s) return;
				static std::uint32_t lastCell{};
				static Clock::time_point arrived;
				if (id != lastCell) {
					lastCell = id;
					arrived = Clock::now();
					return;
				}
				if (Clock::now() - arrived < 8s) return;
				if (step == Step::diner) {
					log::info("SITE Drumlin {:08X}", id);
					next(Step::market);
					Command("player.moveto 2cdb");
					break;
				}
				log::info("SITE DiamondCity {:08X}", id);
			}
			loads = loaded;
			next(Step::reload);
			Command("load DSD" + token);
			break;
		case Step::check: {
			// The save predates the two signs, so after the load no reference of their base exists: the name the
			// scan last translated must return to the original.
			const auto shared = Name(kShared);
			if (shared != sharedOriginal) {
				if (elapsed < 12s) return;
				log::info("SHARED unloaded name={}", shared);
				return Finish("SHARED_NOT_RESTORED_UNLOADED");
			}
			if (inside && id == room && name == "Inside-" + token && Name(0xF) == "DSD-" + token && ShortName(kShort) == "Short-" + token) {
				log::info("SHARED unloaded name={} original", shared);
				Finish("PASS");
			}
			break;
		}
		default: break;
		}
	}

	void OnMessage(F4SE::MessagingInterface::Message* msg)
	{
		using M = F4SE::MessagingInterface;
		if (msg->type == M::kPostLoadGame) {
			++loaded;
			log::info("POSTLOAD {}", loaded.load());
		}
		if (msg->type == M::kPostSaveGame) {
			++saved;
			log::info("POSTSAVE {}", saved.load());
		}
		if (msg->type != M::kGameDataReady || !msg->data || running.exchange(true)) return;
		log::info("READY {} pid={}", token, ::GetCurrentProcessId());
		std::thread([] {
			while (!done) {
				std::this_thread::sleep_for(500ms);
				if (done || queued.exchange(true)) continue;
				F4SE::GetTaskInterface()->AddTask([] {
					if (!done) Tick();
					queued = false;
				});
			}
		}).detach();
	}
}

F4SE_EXPORT constinit auto F4SEPlugin_Version = []() noexcept {
	F4SE::PluginVersionData data{};
	data.PluginName(Plugin::NAME);
	data.PluginVersion(Plugin::VERSION);
	data.AuthorName("DSD local integration test"sv);
	data.addressIndependence = 1u << 2;
	data.structureIndependence = 1u << 2;
	return data;
}();

F4SE_EXPORT bool F4SEPlugin_Query(const F4SE::QueryInterface* api, F4SE::PluginInfo* info)
{
	info->infoVersion = F4SE::PluginInfo::kVersion;
	info->name = Plugin::NAME.data();
	info->version = Plugin::VERSION.pack();
	return !api->IsEditor() && api->RuntimeVersion() == REL::Version{ 1, 10, 163, 0 };
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* api)
{
	const auto version = api->RuntimeVersion();
	if (api->IsEditor() || (version != REL::Version{ 1, 11, 240, 0 } && version != REL::Version{ 1, 10, 163, 0 })) return false;
	std::ifstream marker("Data/F4SE/Plugins/DSDGameProbe.run");
	if (!(marker >> token) || token.size() != 16 || token.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
	marker >> mode;
	// Consume a one-shot permit held by this run's observer, even when MO2 was
	// started by the desktop instead of inheriting the runner's environment.
	auto event = ::OpenEventA(SYNCHRONIZE, FALSE, ("Local\\DSDGameTest-" + token).c_str());
	if (!event) return false;
	const auto armed = ::WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
	::CloseHandle(event);
	if (!armed) return false;
	F4SE::Init(api);
	REL::IDDB::SetStrictLookup(true);
	spdlog::flush_on(spdlog::level::info);
	log::info("ARMED {} pid={} version={}", token, ::GetCurrentProcessId(), version.string());
	if (!mode.empty() && mode != "survey" && !CrashMode()) {
		const auto ui = F4SE::GetScaleformInterface();
		if (!ui || !ui->Register("DSDGameProbe", ObserveMenu)) return false;
	}
	return F4SE::GetTaskInterface() && F4SE::GetMessagingInterface() && F4SE::GetMessagingInterface()->RegisterListener(OnMessage);
}
