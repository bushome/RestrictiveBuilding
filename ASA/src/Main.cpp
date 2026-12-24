// RestrictiveBuilding - stops players from placing structures on top of the spots that matter: spawn
// points, beaver dams, mission/city/tribute terminals, supply drops, OSD/element drops, explorer notes
// and any custom locations from config.json.
//
// How it works:
//   - Shortly after the server is ready, every actor in the loaded levels is checked against each zone
//     type's ActorClasses. World-owned matches become protected spots. Supply drop points are read from
//     the map's supply crate volumes. The scan repeats every RescanIntervalMinutes and keeps old spots.
//     It looks at a slice of the level actors per second, so no single server tick does the whole map.
//   - APrimalStructure::IsAllowedToBuild is hooked. When the game would allow a placement and the
//     placement point is inside a zone whose Whitelist does not cover the structure, the hook refuses it,
//     and tells the player in chat.
//
// Everything here runs on the game thread (the hook, AsaApi's one-second timer callback and the
// commands), so the globals below need no locking.

#include "API/ARK/Ark.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <cstdint>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ZoneLogic.h"
#include "PluginGuards.h"

#ifndef PROJECT_NAME
#define PROJECT_NAME "RestrictiveBuilding"
#endif

namespace
{
	using namespace RestrictiveBuilding;

	const char* const kHookIsAllowedToBuild =
		"APrimalStructure.IsAllowedToBuild(APlayerController*,UE::Math::TVector<double>,UE::Math::TRotator<double>,FPlacementData&,bool,UE::Math::TRotator<double>,bool,bool,APawn*)";

	const char* const kCmdReload = "RestrictiveBuilding.Reload";
	const char* const kCmdRescan = "RestrictiveBuilding.Rescan";
	const char* const kCmdReport = "RestrictiveBuilding.Report";
	const char* const kCmdNearby = "RestrictiveBuilding.Nearby";
	const char* const kCmdDestroy = "RestrictiveBuilding.DestroyStuff";
	const char* const kTimerId = "RestrictiveBuilding.Timer";

	// Field paths the scan reads. Both exist in the game's own symbol data.
	const char* const kLevelActorsField = "ULevel.Actors2";

	// IsAllowedToBuild returns 1 when the game allows a placement (seen in placement traces on ASA and ASE).
	// The plugin refuses by returning 0 instead.
	constexpr int kAllowedResult = 1;
	constexpr int kRefuseResult = 0;

	// The first scan waits this long after the server reports itself ready, so late-loading levels are in.
	constexpr int kFirstScanDelaySeconds = 15;

	// Level actors a scan looks at per second. A busy map (200,000+ actors) takes under a minute, and no
	// single tick pays for the whole map.
	constexpr int kScanActorsPerTick = 5000;

	using Clock = std::chrono::steady_clock;

	// What the plugin knows about one UClass, worked out once per class.
	struct ClassEntry
	{
		ClassInfo info;
		unsigned zone_mask = 0;          // built-in zone types this class creates (ClassifyActorClass)
		bool is_supply_volume = false;   // ASupplyCrateSpawningVolume or a subclass
	};

	// Raw view of a game TArray, used where the element type is not declared in the API headers.
	struct RawArray
	{
		unsigned char* data;
		int num;
		int max;
	};

	struct ScanStats
	{
		int scans = 0;
		size_t actors_seen = 0;
		size_t supply_volumes = 0;
		size_t supply_points_read = 0;
		size_t supply_stride = 0;     // element size found for the supply spawn point list (0: unknown)
		bool supply_unreadable = false;
		std::string supply_problem;   // why, for the log
		double last_scan_ms = 0.0;      // time spent scanning, summed over the ticks
		double last_scan_seconds = 0.0; // wall time from start to finish
		double last_scan_worst_tick_ms = 0.0;
		// Per zone type: class name -> spots it created (all scans since the last full rebuild).
		std::array<std::map<std::string, int>, kZoneTypeCount> classes;
	};

	// Something remembered per class. The game can unload a class nobody uses and put another one at its address, so the
	// weak pointer decides whether an entry still belongs to the class asked for.
	template <typename Value>
	class ClassCache
	{
	public:
		const Value* Find(UClass* cls)
		{
			const auto found = entries_.find(cls);
			return found != entries_.end() && found->second.cls.Get() == cls ? &found->second.value : nullptr;
		}

		const Value& Store(UClass* cls, Value value)
		{
			Entry& entry = entries_[cls];
			entry.cls = GetWeakReference(cls);
			entry.value = std::move(value);
			return entry.value;
		}

		void Clear() { entries_.clear(); }

	private:
		struct Entry
		{
			TWeakObjectPtr<UClass> cls;
			Value value{};
		};
		std::unordered_map<UClass*, Entry> entries_;
	};

	Settings g_settings;
	bool g_settings_loaded = false;
	ZoneRegistry g_zones;
	ScanStats g_stats;
	ClassCache<ClassEntry> g_class_cache;
	std::unordered_map<AShooterPlayerController*, Clock::time_point> g_last_message;

	bool g_hook_installed = false;
	bool g_initialized = false;
	std::atomic<DWORD> g_game_thread{ 0 };
	std::string g_help_command; // registered chat command, if any
	PluginGuards::Registration g_help_registration; // g_help_command's registration; replaced on rename

	int g_ready_seconds = 0;     // seconds since the server reported ready
	bool g_first_scan_done = false;
	bool g_forget_beaver_dams = false; // the rules for BeaverSpawns changed: the next full scan drops the old spots
	int g_seconds_since_scan = 0;

	// A scan in progress. Matches keep their location and class name, not the actor, so an actor that
	// goes away mid-scan (a destroyed beaver dam) leaves nothing stale behind. Spots found earlier stay in
	// force until the scan finishes, so placements are never unprotected while it runs.
	// Set of actor pointers seen by a scan, used to check that a supply volume's spawn point entries are
	// real actors. One flat table sized from the previous scan: inserting never allocates per element and
	// never rehashes mid-scan (which made one slice of the scan cost several ms), and releasing it at the
	// end is a single free instead of one per actor.
	class PointerSet
	{
	public:
		void Reserve(size_t expected)
		{
			size_t capacity = 1024;
			while (capacity < expected * 2)
				capacity <<= 1;
			slots_.assign(capacity, 0);
			size_ = 0;
		}

		void Insert(const void* pointer)
		{
			const uintptr_t value = reinterpret_cast<uintptr_t>(pointer);
			if (value == 0)
				return;
			if ((size_ + 1) * 2 > slots_.size())
				Grow();
			size_t index = Slot(value);
			while (slots_[index] != 0)
			{
				if (slots_[index] == value)
					return;
				index = (index + 1) & (slots_.size() - 1);
			}
			slots_[index] = value;
			++size_;
		}

		size_t count(const void* pointer) const
		{
			const uintptr_t value = reinterpret_cast<uintptr_t>(pointer);
			if (value == 0 || slots_.empty())
				return 0;
			size_t index = Slot(value);
			while (slots_[index] != 0)
			{
				if (slots_[index] == value)
					return 1;
				index = (index + 1) & (slots_.size() - 1);
			}
			return 0;
		}

		void Release()
		{
			std::vector<uintptr_t>().swap(slots_);
			size_ = 0;
		}

	private:
		size_t Slot(uintptr_t value) const
		{
			// Actors are 16-byte aligned; drop the low bits, then spread with a multiplicative hash.
			return static_cast<size_t>(((value >> 4) * 0x9E3779B97F4A7C15ull) >> 20) & (slots_.size() - 1);
		}

		// Only when the map grew past twice the previous scan; a fresh table is built.
		void Grow()
		{
			std::vector<uintptr_t> old;
			old.swap(slots_);
			slots_.assign((std::max)(old.size() * 2, static_cast<size_t>(1024)), 0);
			size_ = 0;
			for (uintptr_t value : old)
			{
				if (value != 0)
					Insert(reinterpret_cast<const void*>(value));
			}
		}

		std::vector<uintptr_t> slots_;
		size_t size_ = 0;
	};

	struct PendingSpot
	{
		Vec3 location;
		std::string source;
		unsigned mask = 0;
	};

	struct ScanJob
	{
		bool running = false;
		bool rebuild = false;
		size_t level = 0;
		int32 actor = 0;
		Clock::time_point started{};
		double busy_ms = 0.0;
		double worst_tick_ms = 0.0;
		size_t seen = 0;
		PointerSet known;
		std::vector<TWeakObjectPtr<AActor>> supply_volumes;
		std::vector<PendingSpot> matches;
	};
	ScanJob g_scan;

	// ------------------------------------------------------------------------------------------
	// Helpers
	// ------------------------------------------------------------------------------------------

	std::string ToUtf8(const FString& text)
	{
		return AsaApi::Tools::Utf8Encode(std::wstring(*text));
	}

	FString FromUtf8(const std::string& text)
	{
		return FString(AsaApi::Tools::Utf8Decode(text));
	}

	Vec3 ToVec(const FVector& v)
	{
		return Vec3{ v.X, v.Y, v.Z };
	}

	FVector ToFVector(const Vec3& v)
	{
		return FVector(v.x, v.y, v.z);
	}

	UWorld* World()
	{
		return AsaApi::GetApiUtils().GetWorld();
	}

	const ClassEntry& EntryFor(UClass* cls)
	{
		static const ClassEntry empty;
		if (cls == nullptr)
			return empty;

		if (const ClassEntry* known = g_class_cache.Find(cls))
			return *known;

		ClassEntry entry;

		// Own class first, then every parent up to UObject, blueprint and native alike.
		int depth = 0;
		for (UStruct* current = cls; current != nullptr && depth < 32; current = current->SuperStructField(), ++depth)
			entry.info.class_chain.push_back(current->NameField().ToString().ToString());

		entry.info.blueprint = AsaApi::IApiUtils::GetClassBlueprint(cls).ToString();
		entry.zone_mask = ClassifyActorClass(g_settings, entry.info);

		bool is_pawn = false;
		for (const std::string& name : entry.info.class_chain)
		{
			entry.is_supply_volume = entry.is_supply_volume || name == "SupplyCrateSpawningVolume";
			is_pawn = is_pawn || name == "Pawn";
		}

		// Creatures and characters never create zones, whatever their name matches (an "Obelisk" squid).
		if (is_pawn)
			entry.zone_mask = 0;

		return g_class_cache.Store(cls, std::move(entry));
	}

	std::string ShortChain(const ClassInfo& info, size_t count = 3)
	{
		std::string text;
		for (size_t i = 0; i < info.class_chain.size() && i < count; ++i)
		{
			if (i > 0)
				text += " <- ";
			text += info.class_chain[i];
		}
		return text.empty() ? std::string("?") : text;
	}

	std::string OwnClassName(const ClassInfo& info)
	{
		return info.class_chain.empty() ? std::string("?") : info.class_chain.front();
	}

	std::string ZoneMaskNames(unsigned mask)
	{
		std::string text;
		for (size_t i = 0; i < kZoneTypeCount; ++i)
		{
			if ((mask & (1u << i)) == 0)
				continue;
			if (!text.empty())
				text += ",";
			text += ZoneTypeKey(ZoneTypeAt(i));
		}
		return text;
	}

	void SendChat(AShooterPlayerController* player, const std::string& text)
	{
		const std::wstring wide_text = AsaApi::Tools::Utf8Decode(text);
		// The finished text is an argument, never the format string, so braces in it are safe.
		AsaApi::GetApiUtils().SendChatMessage(player, FromUtf8(g_settings.chat.sender), L"{}", wide_text.c_str());
	}

	void SendAdmin(AShooterPlayerController* player, const std::string& text, bool ok = true)
	{
		std::istringstream lines(text);
		std::string line;
		while (std::getline(lines, line))
		{
			const std::wstring wide_line = AsaApi::Tools::Utf8Decode(line);
			AsaApi::GetApiUtils().SendServerMessage(player, ok ? FColorList::Green : FColorList::Red, L"{}", wide_line.c_str());
		}
	}

	// ------------------------------------------------------------------------------------------
	// Scanning
	// ------------------------------------------------------------------------------------------

	// Copies a pointer-sized value from game memory, returning false instead of crashing if the
	// address cannot be read. No C++ objects in here: __try needs a function without unwinding.
	bool ReadPointerGuarded(const unsigned char* base, size_t offset, const void** out)
	{
		__try
		{
			*out = *reinterpret_cast<const void* const*>(base + offset);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	template <typename Visitor>
	void ForEachWorldActor(UWorld* world, Visitor&& visit)
	{
		for (const TObjectPtr<ULevel>& level_ptr : world->LevelsField())
		{
			ULevel* level = level_ptr.Get();
			if (level == nullptr)
				continue;

			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			for (AActor* actor : actors)
			{
				if (actor != nullptr)
					visit(actor);
			}
		}
	}

	void AddSpot(ZoneType type, const Vec3& location, const std::string& source)
	{
		if (g_zones.Add(type, location, source))
			++g_stats.classes[static_cast<size_t>(type)][source];
	}

	std::string FieldKind(FField* field)
	{
		auto* kind = *GetNativePointerField<void**>(field, "FField.ClassPrivate");
		return kind ? GetNativePointerField<FName*>(kind, "FFieldClass.Name")->ToString().ToString() : std::string{};
	}

	void ReadSupplyDropPoints(std::vector<TWeakObjectPtr<AActor>>& volumes, const PointerSet& known)
	{
		const auto unreadable = [](const char* problem)
		{
			g_stats.supply_unreadable = true;
			g_stats.supply_problem = problem;
		};

		for (auto& ref : volumes)
		{
			auto* volume = ref.Get();
			if (!volume || volume->GetWorld() != World())
				continue;

			auto* field = volume->ClassField()->FindPropertyByName(FName("LinkedSpawnPointEntries"));
			if (!field || FieldKind(field) != "ArrayProperty" || field->ArrayDimField() != 1 ||
			    field->ElementSizeField() != sizeof(RawArray) || field->Offset_InternalField() < 0 ||
			    volume->ClassField()->PropertiesSizeField() - field->Offset_InternalField() < static_cast<int>(sizeof(RawArray)))
			{
				unreadable("LinkedSpawnPointEntries is missing or not the expected list");
				continue;
			}
			auto* inner = *GetNativePointerField<FProperty**>(field, "FArrayProperty.Inner");
			if (!inner || inner->ElementSizeField() <= 0 || FieldKind(inner) != "StructProperty")
			{
				unreadable("the entries of LinkedSpawnPointEntries are not structs");
				continue;
			}
			auto* entry = *GetNativePointerField<UScriptStruct**>(inner, "FStructProperty.Struct");
			const int stride = inner->ElementSizeField();
			// The entry has more than one actor member (its spawn point and an enemy spawn zone manager), so the
			// spawn point is picked by name. Its type and place are checked before anything is read through it.
			FProperty* member = nullptr;
			int fields = 0;
			for (auto* candidate = entry ? entry->ChildPropertiesField() : nullptr;
			     candidate && fields++ < 128; candidate = candidate->NextField())
			{
				if (candidate->NamePrivateField().ToString() == FString("LinkedSpawnPoint"))
				{
					member = static_cast<FProperty*>(candidate);
					break;
				}
			}
			if (!member)
			{
				unreadable("the entries have no LinkedSpawnPoint");
				continue;
			}
			const std::string kind = FieldKind(member);
			if ((kind != "ObjectProperty" && kind != "ObjectPtrProperty") || member->ArrayDimField() != 1 ||
			    member->ElementSizeField() != sizeof(AActor*) || member->Offset_InternalField() < 0 ||
			    member->Offset_InternalField() > stride - static_cast<int>(sizeof(AActor*)))
			{
				unreadable("LinkedSpawnPoint is not the expected type or size");
				continue;
			}
			auto* cls = *GetNativePointerField<UClass**>(member, "FObjectPropertyBase.PropertyClass");
			if (!cls || !cls->IsChildOf(AActor::StaticClass()))
			{
				unreadable("LinkedSpawnPoint does not hold an actor");
				continue;
			}

			const auto* entries = reinterpret_cast<const RawArray*>(
				reinterpret_cast<const unsigned char*>(volume) + field->Offset_InternalField());
			if (!entries->data || entries->num <= 0 || entries->num > entries->max)
				continue;
			g_stats.supply_stride = stride;
			for (int i = 0; i < entries->num; ++i)
			{
				const void* pointer = nullptr;
				const size_t offset = static_cast<size_t>(i) * stride + member->Offset_InternalField();
				if (!ReadPointerGuarded(entries->data, offset, &pointer))
					break;
				if (!pointer || !known.count(pointer))
					continue;
				auto* point = static_cast<AActor*>(const_cast<void*>(pointer));
				if (point->GetWorld() != World())
					continue;
				const auto& point_entry = EntryFor(point->ClassField());
				if (point_entry.is_supply_volume)
					continue;
				++g_stats.supply_points_read;
				AddSpot(ZoneType::SupplyDrops, ToVec(point->GetLocation()), OwnClassName(point_entry.info));
			}
		}
	}

	/**
	 * \brief Starts a scan of the loaded levels; StepScan does the work a slice per second. rebuild=true
	 * replaces every spot found so far when the scan finishes (used after a config reload, because
	 * ActorClasses or BPIgnore may have changed). A scan already running starts over.
	 */
	void StartScan(bool rebuild)
	{
		const bool was_rebuild = g_scan.running && g_scan.rebuild;
		g_scan = ScanJob();
		g_scan.running = true;
		g_scan.rebuild = rebuild || was_rebuild;
		g_scan.started = Clock::now();
		// Room for a map 25% larger than the last one seen (or 256k actors on the first scan).
		if (g_settings.read_supply_volumes)
			g_scan.known.Reserve(g_stats.actors_seen > 0 ? g_stats.actors_seen + g_stats.actors_seen / 4 : 262144);
	}

	void FinishScan()
	{
		g_scan.running = false;

		if (g_scan.rebuild)
		{
			// A dam that is harvested right now can't be found again, so earlier dams stay unless their rules changed.
			constexpr size_t beavers = static_cast<size_t>(ZoneType::BeaverSpawns);
			const bool keep_dams = !std::exchange(g_forget_beaver_dams, false);
			if (keep_dams)
				g_zones.ClearExcept(ZoneType::BeaverSpawns);
			else
				g_zones.Clear();
			for (size_t i = 0; i < kZoneTypeCount; ++i)
			{
				if (i != beavers || !keep_dams)
					g_stats.classes[i].clear();
			}
			g_stats.supply_points_read = 0;
			g_stats.supply_unreadable = false;
			g_stats.supply_problem.clear();
		}

		for (const PendingSpot& spot : g_scan.matches)
		{
			for (size_t i = 0; i < kZoneTypeCount; ++i)
			{
				if (spot.mask & (1u << i))
					AddSpot(ZoneTypeAt(i), spot.location, spot.source);
			}
		}

		// Supply crate volumes and their spawn points are part of the map and stay for its lifetime.
		g_stats.supply_volumes = g_scan.supply_volumes.size();
		if (g_settings.read_supply_volumes)
			ReadSupplyDropPoints(g_scan.supply_volumes, g_scan.known);

		++g_stats.scans;
		g_stats.actors_seen = g_scan.seen;
		g_stats.last_scan_ms = g_scan.busy_ms;
		g_stats.last_scan_seconds = std::chrono::duration<double>(Clock::now() - g_scan.started).count();
		g_stats.last_scan_worst_tick_ms = g_scan.worst_tick_ms;
		g_seconds_since_scan = 0;

		if (g_settings.log_scans)
		{
			std::string counts;
			for (size_t i = 0; i < kZoneTypeCount; ++i)
			{
				counts += (i ? ", " : "");
				counts += std::string(ZoneTypeKey(ZoneTypeAt(i))) + "=" + std::to_string(g_zones.Count(ZoneTypeAt(i)));
			}

			Log::GetLog()->info("Scan {}: {} actors in {:.0f} s ({:.0f} ms of work, worst tick {:.1f} ms). Spots: {}",
				g_stats.scans, g_scan.seen, g_stats.last_scan_seconds, g_stats.last_scan_ms, g_stats.last_scan_worst_tick_ms,
				counts);
		}

		if (g_stats.supply_unreadable)
			Log::GetLog()->warn("Supply drop points could not be read ({} supply crate volume(s) found): {}. SupplyDrops "
				"ActorClasses still apply", g_stats.supply_volumes, g_stats.supply_problem);

		g_scan.known.Release();
		g_scan.supply_volumes.clear();
		g_scan.matches.clear();
	}

	// One slice of the scan: up to kScanActorsPerTick level actors.
	void StepScan()
	{
		UWorld* world = World();
		if (world == nullptr)
			return;

		const auto tick_start = Clock::now();
		int budget = kScanActorsPerTick;
		auto& levels = world->LevelsField();

		while (budget > 0)
		{
			if (g_scan.level >= static_cast<size_t>(levels.Num()))
				break;

			ULevel* level = levels[static_cast<int32>(g_scan.level)].Get();
			if (level == nullptr)
			{
				++g_scan.level;
				g_scan.actor = 0;
				continue;
			}

			TArray<AActor*>& actors = *GetNativePointerField<TArray<AActor*>*>(level, kLevelActorsField);
			while (budget > 0 && g_scan.actor < actors.Num())
			{
				AActor* actor = actors[g_scan.actor++];
				--budget;
				if (actor == nullptr)
					continue;

				++g_scan.seen;
				if (g_settings.read_supply_volumes)
					g_scan.known.Insert(actor);

				const ClassEntry& entry = EntryFor(actor->ClassField());
				if (entry.is_supply_volume)
					g_scan.supply_volumes.push_back(GetWeakReference(actor));

				// Player and tribe owned actors never create a zone (a Tek Transmitter is a tribute terminal).
				if (entry.zone_mask != 0 && actor->TargetingTeamField() < kFirstPlayerTeam)
					g_scan.matches.push_back({ ToVec(actor->GetLocation()), OwnClassName(entry.info), entry.zone_mask });
			}
			if (g_scan.actor >= actors.Num())
			{
				++g_scan.level;
				g_scan.actor = 0;
			}
		}

		const double ms = std::chrono::duration<double, std::milli>(Clock::now() - tick_start).count();
		g_scan.busy_ms += ms;
		g_scan.worst_tick_ms = (std::max)(g_scan.worst_tick_ms, ms);

		if (g_scan.level >= static_cast<size_t>(levels.Num()))
			FinishScan();
	}

	// ------------------------------------------------------------------------------------------
	// Config
	// ------------------------------------------------------------------------------------------

	Settings LoadSettings()
	{
		const std::string path = AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/" PROJECT_NAME "/config.json";

		std::ifstream file(path);
		if (!file.is_open())
			throw std::runtime_error("cannot open " + path);

		nlohmann::json root;
		try
		{
			// Last argument: allow // and /* */ comments in config.json.
			root = nlohmann::json::parse(file, nullptr, true, true);
		}
		catch (const nlohmann::json::exception& error)
		{
			throw std::runtime_error(std::string("config.json is not valid JSON: ") + error.what());
		}

		return ParseSettings(root);
	}

	void HelpChat(AShooterPlayerController* player, FString* message, int mode, int something);

	void RegisterHelpCommand()
	{
		if (g_help_command == g_settings.chat.help_command)
			return;

		g_help_registration.Reset(); // the old name goes before the new one is added

		g_help_command = g_settings.chat.help_command;
		if (!g_help_command.empty())
			g_help_registration = PluginGuards::ChatCommand(FString(g_help_command), &HelpChat);
	}

	bool ReloadSettings(std::string& error)
	{
		try
		{
			Settings loaded = LoadSettings();

			for (const std::string& warning : loaded.warnings)
				Log::GetLog()->warn("Config: {}", warning);

			if (!SameActorRules(g_settings, loaded, ZoneType::BeaverSpawns))
				g_forget_beaver_dams = true;
			g_settings = std::move(loaded);
			g_settings_loaded = true;
			g_class_cache.Clear(); // zone masks depend on ActorClasses and BPIgnore
			RegisterHelpCommand();

			Log::GetLog()->info("Config loaded: plugin {}, {} custom location(s)",
				g_settings.enabled ? "enabled" : "disabled", g_settings.custom_locations.size());
			return true;
		}
		catch (const std::exception& exception)
		{
			error = exception.what();
			return false;
		}
	}

	// ------------------------------------------------------------------------------------------
	// Placement hook
	// ------------------------------------------------------------------------------------------

	void OnRefused(AShooterPlayerController* player, const ZoneHit& hit, bool admin, const ClassInfo& structure)
	{
		const auto now = Clock::now();
		auto& last = g_last_message[player];
		const bool cooled_down = last == Clock::time_point{}
			|| std::chrono::duration<double>(now - last).count() >= g_settings.chat.cooldown_seconds;

		if (cooled_down)
		{
			last = now;
			SendChat(player, BlockedMessage(g_settings, hit, admin));
		}

		if (g_settings.log_blocked)
		{
			Log::GetLog()->info("Refused {} for {} ({}): {} \"{}\" at {} of {} foundations",
				OwnClassName(structure), ToUtf8(AsaApi::IApiUtils::GetEOSIDFromController(player)),
				ToUtf8(AsaApi::IApiUtils::GetCharacterName(player)),
				hit.custom ? "custom location" : ZoneTypeKey(hit.type), hit.source,
				FormatFoundations(hit.distance), FormatFoundations(hit.radius));
		}
	}

	bool ShouldRefuse(APrimalStructure* structure, APlayerController* controller, const FVector& location)
	{
		if (!g_settings_loaded || !g_settings.enabled || structure == nullptr || controller == nullptr)
			return false;

		if (!controller->IsA(AShooterPlayerController::GetPrivateStaticClass()))
			return false;

		auto* player = static_cast<AShooterPlayerController*>(controller);
		const bool admin = player->bIsAdmin()();
		if (admin && g_settings.allow_admins)
			return false;

		const ClassEntry& structure_entry = EntryFor(structure->ClassField());

		static const ClassInfo no_item;
		UClass* item_class = structure->GetConsumesPrimalItem().uClass;
		const ClassInfo& item = item_class != nullptr ? EntryFor(item_class).info : no_item;

		const std::optional<ZoneHit> hit = g_zones.FindBlockingZone(g_settings, ToVec(location), structure_entry.info, item);
		if (!hit)
			return false;

		OnRefused(player, *hit, admin, structure_entry.info);
		return true;
	}


	DECLARE_HOOK(APrimalStructure_IsAllowedToBuild, int, APrimalStructure*, APlayerController*, UE::Math::TVector<double>,
		UE::Math::TRotator<double>, FPlacementData*, bool, UE::Math::TRotator<double>, bool, bool, APawn*);

	int Hook_APrimalStructure_IsAllowedToBuild(APrimalStructure* _this, APlayerController* PC, UE::Math::TVector<double> AtLocation,
		UE::Math::TRotator<double> AtRotation, FPlacementData* OutPlacementData, bool bDontAdjustForMaxRange,
		UE::Math::TRotator<double> PlayerViewRotation, bool bFinalPlacement, bool bUseOriginalOutPlacementData, APawn* BuildingPawnOverride)
	{
		const int result = APrimalStructure_IsAllowedToBuild_original(_this, PC, AtLocation, AtRotation, OutPlacementData,
			bDontAdjustForMaxRange, PlayerViewRotation, bFinalPlacement, bUseOriginalOutPlacementData, BuildingPawnOverride);

		// Historical note from the retired placement probe:
		// Placement trace while testing (LogBlockedPlacements): every call, with the game's own result.

		// Only placements the game itself allows are checked; a refusal from the game stands as it is.
		if (result != kAllowedResult || g_game_thread.load(std::memory_order_relaxed) != GetCurrentThreadId())
			return result;

		try
		{
			if (ShouldRefuse(_this, PC, AtLocation))
				return kRefuseResult;
		}
		catch (const std::exception& exception)
		{
			Log::GetLog()->error("Placement check failed: {}", exception.what());
		}
		catch (...)
		{
			Log::GetLog()->error("Placement check failed: {}", "unknown exception");
		}

		return result;
	}

	// ------------------------------------------------------------------------------------------
	// Commands
	// ------------------------------------------------------------------------------------------

	// The words after the command name, e.g. "RestrictiveBuilding.Nearby 20" -> { "20" }.
	std::vector<std::string> CommandArgs(FString* command)
	{
		std::vector<std::string> args;
		if (command == nullptr)
			return args;

		std::istringstream words(ToUtf8(*command));
		std::string word;
		words >> word; // the command itself
		while (words >> word)
			args.push_back(word);
		return args;
	}

	double ArgNumber(const std::vector<std::string>& args, size_t index, double fallback)
	{
		if (index >= args.size())
			return fallback;
		try
		{
			const double value = std::stod(args[index]);
			return value > 0.0 ? value : fallback;
		}
		catch (const std::exception&)
		{
			return fallback;
		}
	}

	// Without a config the settings are only built-in defaults: no whitelists, and ranges nobody chose.
	std::string NoConfigText()
	{
		return std::string("RestrictiveBuilding: config.json is not loaded, so nothing is protected. Fix it and run ") + kCmdReload + ".";
	}

	std::string ReportText(FString* command)
	{
		if (!g_settings_loaded)
			return NoConfigText();

		const auto args = CommandArgs(command);
		const bool verbose = !args.empty() && ToLower(args[0]) == "verbose";
		std::ostringstream out;
		out << "RestrictiveBuilding (" << (g_settings.enabled ? "enabled" : "DISABLED") << "): "
			<< g_stats.scans << " scan(s), last " << g_stats.actors_seen << " actors in "
			<< static_cast<int>(g_stats.last_scan_seconds) << " s (" << static_cast<int>(g_stats.last_scan_ms)
			<< " ms of work, worst tick " << static_cast<int>(g_stats.last_scan_worst_tick_ms) << " ms)"
			<< (g_scan.running ? "; a scan is running now" : "") << "\n";

		for (size_t i = 0; i < kZoneTypeCount; ++i)
		{
			const ZoneType type = ZoneTypeAt(i);
			const ZoneTypeSettings& zone_settings = g_settings.types[i];
			out << ZoneTypeKey(type) << ": " << g_zones.Count(type) << " spot(s), "
				<< (zone_settings.enabled ? FormatFoundations(zone_settings.range_foundations * kFoundationUnits) + " foundations" : std::string("off"));

			if (verbose)
			{
				// The classes that created the spots, most first.
				std::vector<std::pair<std::string, int>> classes(g_stats.classes[i].begin(), g_stats.classes[i].end());
				std::sort(classes.begin(), classes.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
				for (size_t c = 0; c < classes.size(); ++c)
					out << (c == 0 ? " - " : ", ") << classes[c].first << " x" << classes[c].second;
			}

			if (type == ZoneType::SupplyDrops)
			{
				out << " (" << g_stats.supply_volumes << " volume(s)";
				if (!g_settings.read_supply_volumes)
					out << ", volume reading off";
				else if (g_stats.supply_unreadable)
					out << ", spawn points unreadable";
				out << ")";
			}
			out << "\n";
		}

		size_t custom = 0;
		g_zones.ForEachZone(g_settings, [&custom](const ZoneHit& hit)
			{
				custom += hit.custom ? 1 : 0;
				return true;
			});
		out << "Custom locations enabled: " << custom;
		if (!verbose)
			out << "\nFor details by class, run " << kCmdReport << " verbose.";
		return out.str();
	}

	std::string ReloadCommandText()
	{
		std::string error;
		if (!ReloadSettings(error))
		{
			Log::GetLog()->error("Config reload failed: {}", error);
			return "RestrictiveBuilding: reload failed - " + error;
		}

		StartScan(true);
		g_first_scan_done = true;
		return "RestrictiveBuilding: config reloaded; rescan started (" + std::to_string(g_zones.Total()) +
			" spots stay in force until it finishes, under a minute)";
	}

	std::string RescanCommandText()
	{
		if (!g_settings_loaded)
			return NoConfigText();

		StartScan(true);
		g_first_scan_done = true;
		return "RestrictiveBuilding: rescan started (" + std::to_string(g_zones.Total()) +
			" spots stay in force until it finishes, under a minute)";
	}

	std::string DestroyStuffText(bool confirm)
	{
		if (!g_settings_loaded)
			return NoConfigText();
		if (!g_settings.enabled)
			return std::string("RestrictiveBuilding is turned off (General \"Enabled\" is false), so ") + kCmdDestroy + " does nothing.";

		struct Victim
		{
			APrimalStructure* structure;
			std::string zone;
		};

		std::unordered_map<AActor*, Victim> victims;
		UClass* structure_class = APrimalStructure::GetPrivateStaticClass();

		g_zones.ForEachZone(g_settings, [&](const ZoneHit& hit)
			{
				const TArray<AActor*> actors = AsaApi::GetApiUtils().GetAllActorsInRange(ToFVector(hit.center),
					static_cast<float>(hit.radius), EServerOctreeGroup::STRUCTURES);

				for (AActor* actor : actors)
				{
					if (actor == nullptr || victims.count(actor) != 0 || !actor->IsA(structure_class))
						continue;
					if (actor->TargetingTeamField() < kFirstPlayerTeam)
						continue; // never touch the map's own structures

					auto* structure = static_cast<APrimalStructure*>(actor);
					if (structure->SaddleDinoField().Get() != nullptr)
						continue; // built on a platform saddle; it only passes by

					if (Distance(ToVec(actor->GetLocation()), hit.center) > hit.radius)
						continue;

					const ClassInfo& info = EntryFor(actor->ClassField()).info;
					UClass* item_class = structure->GetConsumesPrimalItem().uClass;
					static const ClassInfo no_item;
					const ClassInfo& item = item_class != nullptr ? EntryFor(item_class).info : no_item;
					if (ZoneRegistry::IsWhitelisted(g_settings, hit, info, item))
						continue;

					victims.emplace(actor, Victim{ structure, std::string(hit.custom ? "custom location" : ZoneTypeKey(hit.type)) + " " + hit.source });
				}
				return true;
			});

		if (!confirm)
		{
			std::map<std::string, int> per_zone;
			for (const auto& [actor, victim] : victims)
				++per_zone[victim.zone];

			std::string text = "RestrictiveBuilding: " + std::to_string(victims.size()) + " player structure(s) are inside protected areas.";
			for (const auto& [zone, count] : per_zone)
				text += "\n  " + zone + ": " + std::to_string(count);
			if (!victims.empty())
				text += "\nRun \"" + std::string(kCmdDestroy) + " confirm\" to destroy them.";
			return text;
		}

		for (const auto& [actor, victim] : victims)
		{
			const FVector location = actor->GetLocation();
			Log::GetLog()->info("DestroyStuff: destroying {} of team {} at ({:.0f}, {:.0f}, {:.0f}) in {}",
				OwnClassName(EntryFor(actor->ClassField()).info), actor->TargetingTeamField(), location.X, location.Y, location.Z, victim.zone);
			victim.structure->Destroy(false, true);
		}

		return "RestrictiveBuilding: destroyed " + std::to_string(victims.size()) + " structure(s)";
	}

	std::string NearbyText(AShooterPlayerController* player, double foundations)
	{
		UWorld* world = World();
		if (world == nullptr)
			return "No world";

		const Vec3 origin = ToVec(AsaApi::IApiUtils::GetPosition(player));
		const double radius = foundations * kFoundationUnits;

		struct Found
		{
			double distance;
			AActor* actor;
		};
		std::vector<Found> found;
		ForEachWorldActor(world, [&](AActor* actor)
			{
				const double distance = Distance(ToVec(actor->GetLocation()), origin);
				if (distance > radius || actor->TargetingTeamField() >= kFirstPlayerTeam)
					return; // players' own things are never zones

				// Buffs and controllers ride along with characters, and plain meshes are scenery: never zones.
				const ClassInfo& info = EntryFor(actor->ClassField()).info;
				if (!info.class_chain.empty() && info.class_chain.front() == "StaticMeshActor")
					return;
				for (const std::string& name : info.class_chain)
				{
					if (name == "PrimalBuff" || name == "Controller")
						return;
				}
				found.push_back(Found{ distance, actor });
			});

		std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.distance < b.distance; });

		std::ostringstream out;
		out << found.size() << " actor(s) within " << FormatFoundations(radius) << " foundations (nearest first, full list in ArkApi.log):";
		Log::GetLog()->info("Nearby: {} actor(s) within {} foundations of ({:.0f}, {:.0f}, {:.0f})", found.size(),
			FormatFoundations(radius), origin.x, origin.y, origin.z);

		size_t shown = 0;
		for (const Found& entry : found)
		{
			const ClassEntry& info = EntryFor(entry.actor->ClassField());
			const int team = entry.actor->TargetingTeamField();
			const std::string zones = info.zone_mask != 0 ? ZoneMaskNames(info.zone_mask) : "-";

			Log::GetLog()->info("  {} fdn: {} | team {} | zones {} | {}", FormatFoundations(entry.distance),
				ShortChain(info.info, 8), team, zones, info.info.blueprint);

			if (shown < 15)
			{
				out << "\n" << FormatFoundations(entry.distance) << ": " << ShortChain(info.info) << " [" << zones << "]";
				++shown;
			}
		}
		return out.str();
	}

	AShooterPlayerController* AdminFrom(APlayerController* controller)
	{
		auto* player = static_cast<AShooterPlayerController*>(controller);
		if (player == nullptr || !player->bIsAdmin()())
			return nullptr;
		return player;
	}

	void ConsoleReload(APlayerController* controller, FString*, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const std::string text = ReloadCommandText();
			SendAdmin(admin, text, text.find("reload failed") == std::string::npos);
		}
	}

	void ConsoleRescan(APlayerController* controller, FString*, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
			SendAdmin(admin, RescanCommandText());
	}

	void ConsoleReport(APlayerController* controller, FString* command, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const std::string text = ReportText(command);
			Log::GetLog()->info("Report:\n{}", text);
			SendAdmin(admin, text);
		}
	}

	void ConsoleNearby(APlayerController* controller, FString* command, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
			SendAdmin(admin, NearbyText(admin, ArgNumber(CommandArgs(command), 0, 10.0)));
	}

	void ConsoleDestroy(APlayerController* controller, FString* command, bool)
	{
		if (AShooterPlayerController* admin = AdminFrom(controller))
		{
			const std::vector<std::string> args = CommandArgs(command);
			SendAdmin(admin, DestroyStuffText(!args.empty() && ToLower(args[0]) == "confirm"));
		}
	}

	void RconReply(RCONClientConnection* connection, RCONPacket* packet, const std::string& text)
	{
		FString reply(text);
		connection->SendMessageW(packet->Id, 0, &reply);
	}

	void RconReload(RCONClientConnection* connection, RCONPacket* packet, UWorld*) { RconReply(connection, packet, ReloadCommandText()); }
	void RconRescan(RCONClientConnection* connection, RCONPacket* packet, UWorld*) { RconReply(connection, packet, RescanCommandText()); }
	void RconReport(RCONClientConnection* connection, RCONPacket* packet, UWorld*) { RconReply(connection, packet, ReportText(&packet->Body)); }

	void RconDestroy(RCONClientConnection* connection, RCONPacket* packet, UWorld*)
	{
		const std::vector<std::string> args = CommandArgs(&packet->Body);
		RconReply(connection, packet, DestroyStuffText(!args.empty() && ToLower(args[0]) == "confirm"));
	}

	void HelpChat(AShooterPlayerController* player, FString* /*message*/, int /*mode*/, int /*something*/)
	{
		if (player == nullptr || !g_settings_loaded)
			return;

		const Vec3 position = ToVec(AsaApi::IApiUtils::GetPosition(player));
		const std::optional<ZoneHit> nearest = g_zones.FindNearestZone(g_settings, position);
		SendChat(player, HelpMessage(g_settings, nearest));
	}

	// ------------------------------------------------------------------------------------------
	// Timer
	// ------------------------------------------------------------------------------------------

	void OnTimer()
	{
		if (AsaApi::GetApiUtils().GetStatus() != AsaApi::ServerStatus::Ready)
			return;

		++g_ready_seconds;
		if (!g_settings_loaded)
			return; // nothing to scan for yet; a successful Reload starts the scan

		if (!g_first_scan_done)
		{
			if (g_ready_seconds >= kFirstScanDelaySeconds)
			{
				g_first_scan_done = true;
				StartScan(true);
			}
		}
		else if (!g_scan.running && g_settings.rescan_minutes > 0 && ++g_seconds_since_scan >= g_settings.rescan_minutes * 60)
		{
			StartScan(false);
		}

		if (g_scan.running)
			StepScan();

		// Forget message cooldowns once a minute.
		if (g_ready_seconds % 60 == 0)
		{
			const auto now = Clock::now();
			for (auto it = g_last_message.begin(); it != g_last_message.end();)
			{
				if (now - it->second > std::chrono::minutes(1))
					it = g_last_message.erase(it);
				else
					++it;
			}
		}
	}

	void SafeTimer()
	{
		try
		{
			OnTimer();
		}
		catch (const std::exception& exception)
		{
			Log::GetLog()->error("Timer failed: {}", exception.what());
		}
	}
} // namespace

namespace
{
	// Everything registered with the API at load (PluginGuards.h). Destroying it removes the commands
	// and the timer, then disables the hook. g_hook_installed mirrors the hook guard. The help chat
	// command is g_help_registration, since reload can rename it.
	struct Registrations
	{
		PluginGuards::HookGuard build_hook;
		std::vector<PluginGuards::Registration> commands; // console/RCON commands and the timer
	};
	std::unique_ptr<Registrations> g_registrations; // created in Plugin_Init, destroyed in Plugin_Unload

	// Installs a hook the plugin can run without: returns an empty guard if SetHook fails.
	template <class Detour, class Original>
	PluginGuards::HookGuard TryHook(const char* name, Detour detour, Original** original)
	{
		try
		{
			return PluginGuards::HookGuard(name, detour, original);
		}
		catch (const std::exception&)
		{
			return {};
		}
	}
} // namespace

// Called by AsaApi when the plugin is loaded.
extern "C" __declspec(dllexport) void Plugin_Init()
{
	if (g_initialized)
		return;
	Log::Get().Init(PROJECT_NAME);
	for (const char* name : { "FField.ClassPrivate", "FField.NamePrivate", "FFieldClass.Name",
	     "FArrayProperty.Inner", "FStructProperty.Struct", "FObjectPropertyBase.PropertyClass" })
		GetAddress(static_cast<const void*>(nullptr), name);

	std::string error;
	if (!ReloadSettings(error))
	{
		Log::GetLog()->error("Config not loaded: {}", error);
		Log::GetLog()->error("Nothing is protected until config.json is fixed and {} is run", kCmdReload);
	}

	g_registrations = std::make_unique<Registrations>();
	g_registrations->build_hook = TryHook(kHookIsAllowedToBuild, &Hook_APrimalStructure_IsAllowedToBuild,
		&APrimalStructure_IsAllowedToBuild_original);
	g_hook_installed = g_registrations->build_hook.Installed();
	if (!g_hook_installed)
		Log::GetLog()->error("Could not hook {}; placements cannot be checked", kHookIsAllowedToBuild);

	auto& commands = g_registrations->commands;
	commands.push_back(PluginGuards::ConsoleCommand(kCmdReload, &ConsoleReload));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdRescan, &ConsoleRescan));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdReport, &ConsoleReport));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdNearby, &ConsoleNearby));
	commands.push_back(PluginGuards::ConsoleCommand(kCmdDestroy, &ConsoleDestroy));

	commands.push_back(PluginGuards::RconCommand(kCmdReload, &RconReload));
	commands.push_back(PluginGuards::RconCommand(kCmdRescan, &RconRescan));
	commands.push_back(PluginGuards::RconCommand(kCmdReport, &RconReport));
	commands.push_back(PluginGuards::RconCommand(kCmdDestroy, &RconDestroy));

	commands.push_back(PluginGuards::TimerCallback(kTimerId, &SafeTimer));
	g_game_thread.store(GetCurrentThreadId());
	g_initialized = true;
}

// Called by AsaApi when the plugin is unloaded.
extern "C" __declspec(dllexport) void Plugin_Unload()
{
	if (!g_initialized)
		return;
	g_initialized = false;
	g_game_thread.store(0);
	g_help_registration.Reset();
	g_help_command.clear();
	g_registrations.reset(); // removes the commands and the timer, then disables the hook
	g_hook_installed = false;
}
