// Spell Leveling, an SKSE plugin for Skyrim Special Edition.
// Copyright (C) 2026 TheHunterManX
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General
// Public License as published by the Free Software Foundation, either version 3 of the License, or (at your
// option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
// for more details.
//
// You should have received a copy of the GNU General Public License along with this program (see LICENSE.txt).
// If not, see <https://www.gnu.org/licenses/>.
//
// It is built on CommonLibSSE-NG (GPL-3.0-or-later with the Modding Exception and the GPL-3.0 Linking Exception):
// https://github.com/alandtse/CommonLibSSE-NG
#include "progress.h"

#include "config.h"
#include "core.h"

#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

// The game's headers pull in windows.h, whose min/max macros break std::min / std::max.
#undef min
#undef max

namespace progress
{
	namespace
	{
		constexpr std::uint32_t kUniqueId = 'SPLV';
		constexpr std::uint32_t kRecord = 'LVLS';
		constexpr std::uint32_t kRecordVersion = 1;
		// Spells another mod creates while playing (Altar of Spellmaking and the like). They belong to no plugin and get a
		// new form id on every load, so their progress is saved under the spell's name instead.
		constexpr std::uint32_t kDynamicRecord = 'DYNS';
		constexpr std::uint32_t kDynamicRecordVersion = 1;

		struct Info
		{
			RE::SpellItem* spell = nullptr;
			std::string    base;    // the name before this mod touched it
			std::string    plugin;  // file that defines the spell, for the cosave
			std::uint32_t  local = 0;
			bool           dynamic = false;  // created while playing: no plugin, saved by name
			core::Progress progress;
		};

		// Progress for a spell whose plugin is not loaded right now. Kept and written back, so disabling a
		// spell mod for a while does not wipe its levels.
		struct Orphan
		{
			std::string   plugin;
			std::uint32_t local = 0;
			std::uint32_t level = 0;
			double        xp = 0.0;
		};

		constexpr std::size_t kMaxRetired = 20000;

		std::shared_mutex                    g_lock;
		std::unordered_map<RE::FormID, Info> g_spells;
		std::vector<Orphan>                  g_orphans;
		std::vector<RE::BSFixedString>       g_retired;  // names no longer in use, kept alive on purpose

		// Progress read from the save for created spells that have not been seen yet in this session, by name.
		std::unordered_map<std::string, core::Progress> g_dynamicSaved;

		// A spell's name before and after a change, for SkyUI's favourite groups.
		struct Rename
		{
			RE::FormID  id = 0;
			std::string from;
			std::string to;
		};

		// Which tracked spell each effect belongs to: the text hook is handed an effect, not the spell around it.
		// The id is kept next to the pointer so that a created spell can be checked without touching it.
		struct Owner
		{
			const RE::SpellItem* spell = nullptr;
			RE::FormID           id = 0;
		};
		std::unordered_map<const RE::Effect*, Owner> g_effectOwner;

		// A spell's editor id. The game reads the editor id of every record it loads and hands it to the form
		// (TESForm::SetFormEditorID), but a spell does nothing with it, so afterwards it is gone. That call is watched for
		// spells and the id noted, by the spell's object: the object of a spell from a plugin stays for the whole session.
		using SetEditorID_t = bool (*)(RE::TESForm*, const char*);
		SetEditorID_t                                       g_setEditorID = nullptr;
		std::mutex                                          g_editorLock;
		std::unordered_map<const RE::TESForm*, std::string> g_editorIDs;

		bool set_editor_id(RE::TESForm* a_self, const char* a_text)
		{
			if (a_self && a_text && *a_text) {
				std::lock_guard guard(g_editorLock);
				g_editorIDs[a_self] = a_text;
			}
			return g_setEditorID(a_self, a_text);
		}

		// The noted id; failing that, the one powerofthree's Tweaks keeps (when that plugin is loaded). Empty if neither has it.
		std::string editor_id(const RE::TESForm* a_form)
		{
			if (const char* own = a_form->GetFormEditorID(); own && *own) {
				return own;
			}
			{
				std::lock_guard guard(g_editorLock);
				if (const auto it = g_editorIDs.find(a_form); it != g_editorIDs.end()) {
					return it->second;
				}
			}
			using Get_t = const char* (*)(std::uint32_t);
			static const auto get = [] {
				const auto tweaks = GetModuleHandleA("po3_Tweaks");
				return tweaks ? reinterpret_cast<Get_t>(GetProcAddress(tweaks, "GetFormEditorID")) : nullptr;
			}();
			const char* kept = get ? get(a_form->GetFormID()) : nullptr;
			return kept ? kept : "";
		}

		std::uint32_t effective_level(const Info& a_info)
		{
			return core::effective_level(config::get(), a_info.progress.level);
		}

		// The original name is read the first time it is needed, which is after every other plugin has finished its
		// own kDataLoaded work: a mod that renames or retranslates spells at start-up is then respected, not
		// overwritten with an older name.
		void ensure_base(Info& a_info)
		{
			if (a_info.base.empty()) {
				const char* name = a_info.spell->GetName();
				a_info.base = name ? name : "";
			}
		}

		void apply_name(Info& a_info, std::vector<Rename>* a_renames = nullptr)
		{
			ensure_base(a_info);
			const auto  name = core::display_name(config::get(), a_info.base, effective_level(a_info));
			const char* current = a_info.spell->GetName();
			if (!current || name != current) {
				// Something may still hold the old text's pointer (a HUD that shows the equipped spell, another
				// plugin's cache). Keeping a reference to every string we replace means it is never freed under them.
				if (g_retired.size() < kMaxRetired) {
					g_retired.push_back(a_info.spell->fullName);
				}
				if (a_renames && current && !a_info.dynamic) {
					a_renames->push_back({ a_info.spell->GetFormID(), current, name });
				}
				a_info.spell->fullName = RE::BSFixedString(name.c_str());
			}
		}

		// A created spell is only as alive as the mod that made it keeps it: before its form is touched, the game is asked
		// whether that id still leads to the same object.
		bool alive(const Info& a_info, RE::FormID a_id)
		{
			return !a_info.dynamic || RE::TESForm::LookupByID(a_id) == a_info.spell;
		}

		bool is_dynamic_spell(const RE::SpellItem* a_spell)
		{
			return a_spell && a_spell->IsDynamicForm() && a_spell->GetSpellType() == RE::MagicSystem::SpellType::kSpell;
		}

		void forget_effects_of(const RE::SpellItem* a_spell)
		{
			std::erase_if(g_effectOwner, [&](const auto& a_pair) { return a_pair.second.spell == a_spell; });
		}

		// Starts tracking a spell that was created while playing. Its progress comes from the save (by name) or, for a
		// name that is already tracked, from that spell. The write lock must be held. Null if it is not a spell to level.
		Info* adopt(RE::SpellItem* a_spell)
		{
			if (!is_dynamic_spell(a_spell) || a_spell->effects.empty()) {
				return nullptr;
			}
			const char* name = a_spell->GetName();
			if (!name || !*name) {
				return nullptr;
			}
			Info info;
			info.spell = a_spell;
			info.dynamic = true;
			// The mod that made the spell may have saved the name with the level this plugin wrote into it.
			info.base = core::strip_display_name(config::get(), name);
			if (info.base.empty()) {
				return nullptr;
			}
			if (core::spell_filter_match(config::get().excludedSpells, {}, 0, {}, info.base) >= 0) {
				return nullptr;  // left out by ExcludedSpells (a created spell can only be named by its name)
			}
			if (const auto saved = g_dynamicSaved.find(info.base); saved != g_dynamicSaved.end()) {
				info.progress = saved->second;
				g_dynamicSaved.erase(saved);
			} else {
				for (auto it = g_spells.begin(); it != g_spells.end();) {
					auto& other = it->second;
					if (other.dynamic && other.base == info.base && other.spell != a_spell) {
						if (other.progress.level > info.progress.level ||
							(other.progress.level == info.progress.level && other.progress.xp > info.progress.xp)) {
							info.progress = other.progress;
						}
						if (!alive(other, it->first)) {  // taken apart and made again: the new one carries on
							forget_effects_of(other.spell);
							it = g_spells.erase(it);
							continue;
						}
					}
					++it;
				}
			}
			forget_effects_of(a_spell);
			if (const auto old = g_spells.find(a_spell->GetFormID()); old != g_spells.end() && old->second.dynamic &&
				(old->second.progress.level > 0 || old->second.progress.xp > 0.0)) {
				g_dynamicSaved[old->second.base] = old->second.progress;  // the id went to a new spell: the old one keeps its progress by name
			}
			auto& placed = g_spells[a_spell->GetFormID()] = std::move(info);
			for (const auto* effect : a_spell->effects) {
				if (effect) {
					g_effectOwner[effect] = { a_spell, a_spell->GetFormID() };
				}
			}
			apply_name(placed);
			logs::info("progress: now tracking the created spell '{}' ({:08X}) at Lv.{}", placed.base, a_spell->GetFormID(), placed.progress.level);
			return &placed;
		}

		// The entry for a spell, or null. A created spell whose id now belongs to another object is not found.
		Info* find(const RE::SpellItem* a_spell)
		{
			const auto it = g_spells.find(a_spell->GetFormID());
			if (it == g_spells.end() || it->second.spell != a_spell) {
				return nullptr;
			}
			return &it->second;
		}

		void drop_dynamic()
		{
			std::erase_if(g_effectOwner, [](const auto& a_pair) { return a_pair.second.id >= 0xFF000000; });
			std::erase_if(g_spells, [](const auto& a_pair) { return a_pair.second.dynamic; });
			g_dynamicSaved.clear();
		}

		// --- SkyUI's favourite groups ----------------------------------------------------------------------------------

		// SkyUI remembers the spells of a favourite group by SKSE's item id, a hash of the spell's name and form id, and takes
		// out of the group whatever it no longer finds under that number. A level-up changes the name, so the numbers kept by
		// its script (SKI_FavoritesManager, on the quest SKI_FavoritesManagerInstance) are changed along with it.
		RE::TESQuest* favorites_quest()
		{
			static RE::TESQuest* quest = nullptr;
			static bool          searched = false;
			if (!searched) {
				searched = true;
				for (auto* candidate : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESQuest>()) {
					const char* id = candidate ? candidate->GetFormEditorID() : nullptr;
					if (id && _stricmp(id, "SKI_FavoritesManagerInstance") == 0) {
						quest = candidate;
						break;
					}
				}
			}
			return quest;
		}

		void remap_favorites(const std::unordered_map<std::int32_t, std::int32_t>& a_ids)
		{
			auto* quest = a_ids.empty() ? nullptr : favorites_quest();
			auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
			if (!quest || !policy) {
				return;  // no SkyUI
			}
			RE::BSTSmartPointer<RE::BSScript::Object> script;
			if (!vm->FindBoundObject(policy->GetHandleForObject(RE::FormType::Quest, quest), "SKI_FavoritesManager", script) || !script) {
				return;
			}
			std::size_t changed = 0;
			for (const char* name : { "_itemIds1", "_itemIds2", "_groupMainHandItemIds", "_groupOffHandItemIds", "_groupIconItemIds" }) {
				auto* variable = script->GetVariable(name);
				if (!variable || !variable->IsArray()) {
					continue;
				}
				const auto array = variable->GetArray();
				if (!array) {
					continue;
				}
				for (auto& element : *array) {
					if (element.IsInt() && element.GetSInt() != 0) {
						if (const auto it = a_ids.find(element.GetSInt()); it != a_ids.end()) {
							element.SetSInt(it->second);
							++changed;
						}
					}
				}
			}
			if (changed > 0) {
				logs::info("progress: {} entry(ies) of SkyUI's favourite groups follow renamed spells", changed);
			}
		}

		// Queued for the main thread: the script's arrays are not for a loading or event thread to write.
		void queue_favorites(const std::vector<Rename>& a_renames)
		{
			std::unordered_map<std::int32_t, std::int32_t> ids;
			for (const auto& rename : a_renames) {
				const auto from = core::favorites_item_id(rename.from, rename.id);
				const auto to = core::favorites_item_id(rename.to, rename.id);
				if (from != to && from != 0) {
					ids.emplace(from, to);
				}
			}
			if (ids.empty()) {
				return;
			}
			if (const auto* tasks = SKSE::GetTaskInterface()) {
				tasks->AddTask([ids = std::move(ids)] { remap_favorites(ids); });
			}
		}

		void on_save(SKSE::SerializationInterface* a_intfc)
		{
			std::shared_lock lock(g_lock);

			std::vector<Orphan> out = g_orphans;
			auto                created = g_dynamicSaved;  // by name; the further one wins when two share a name
			for (const auto& [id, info] : g_spells) {
				if (info.progress.level > 0 || info.progress.xp > 0.0) {
					if (info.dynamic) {
						auto& kept = created[info.base];
						if (info.progress.level > kept.level || (info.progress.level == kept.level && info.progress.xp > kept.xp)) {
							kept = info.progress;
						}
					} else {
						out.push_back({ info.plugin, info.local, info.progress.level, info.progress.xp });
					}
				}
			}

			if (!a_intfc->OpenRecord(kRecord, kRecordVersion)) {
				logs::error("progress: could not open the cosave record");
				return;
			}
			const auto count = static_cast<std::uint32_t>(out.size());
			bool       ok = a_intfc->WriteRecordData(&count, sizeof(count));
			for (const auto& e : out) {
				const auto len = static_cast<std::uint16_t>(std::min<std::size_t>(e.plugin.size(), 0xFFFF));
				ok = ok && a_intfc->WriteRecordData(&len, sizeof(len));
				ok = ok && a_intfc->WriteRecordData(e.plugin.data(), len);
				ok = ok && a_intfc->WriteRecordData(&e.local, sizeof(e.local));
				ok = ok && a_intfc->WriteRecordData(&e.level, sizeof(e.level));
				ok = ok && a_intfc->WriteRecordData(&e.xp, sizeof(e.xp));
			}
			if (ok) {
				logs::info("progress: saved {} spell(s)", count);
			} else {
				logs::error("progress: writing the cosave record failed");
			}

			if (created.empty()) {
				return;
			}
			if (!a_intfc->OpenRecord(kDynamicRecord, kDynamicRecordVersion)) {
				logs::error("progress: could not open the cosave record for created spells");
				return;
			}
			const auto createdCount = static_cast<std::uint32_t>(created.size());
			ok = a_intfc->WriteRecordData(&createdCount, sizeof(createdCount));
			for (const auto& [name, saved] : created) {
				const auto len = static_cast<std::uint16_t>(std::min<std::size_t>(name.size(), 0xFFFF));
				ok = ok && a_intfc->WriteRecordData(&len, sizeof(len));
				ok = ok && a_intfc->WriteRecordData(name.data(), len);
				ok = ok && a_intfc->WriteRecordData(&saved.level, sizeof(saved.level));
				ok = ok && a_intfc->WriteRecordData(&saved.xp, sizeof(saved.xp));
			}
			if (ok) {
				logs::info("progress: saved {} created spell(s)", createdCount);
			} else {
				logs::error("progress: writing the cosave record for created spells failed");
			}
		}

		void load_created(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version)
		{
			if (a_version != kDynamicRecordVersion) {
				logs::warn("progress: cosave record version {} for created spells is not supported; they start fresh", a_version);
				return;
			}
			std::uint32_t count = 0;
			if (!a_intfc->ReadRecordData(&count, sizeof(count))) {
				return;
			}
			for (std::uint32_t i = 0; i < count; ++i) {
				std::uint16_t  len = 0;
				std::string    name;
				core::Progress saved;
				if (!a_intfc->ReadRecordData(&len, sizeof(len))) {
					logs::error("progress: the cosave record for created spells ends early: {} of {} read", i, count);
					break;
				}
				name.resize(len);
				if (!a_intfc->ReadRecordData(name.data(), len) || !a_intfc->ReadRecordData(&saved.level, sizeof(saved.level)) ||
					!a_intfc->ReadRecordData(&saved.xp, sizeof(saved.xp))) {
					logs::error("progress: the cosave record for created spells ends early: {} of {} read", i, count);
					break;
				}
				g_dynamicSaved[std::move(name)] = saved;
			}
			logs::info("progress: loaded {} created spell(s), waiting for the mod that makes them", g_dynamicSaved.size());
		}

		void on_load(SKSE::SerializationInterface* a_intfc)
		{
			std::uint32_t type = 0;
			std::uint32_t version = 0;
			std::uint32_t length = 0;

			std::unique_lock lock(g_lock);
			for (auto& [id, info] : g_spells) {
				info.progress = {};
			}
			g_orphans.clear();
			drop_dynamic();

			while (a_intfc->GetNextRecordInfo(type, version, length)) {
				if (type == kDynamicRecord) {
					load_created(a_intfc, version);
					continue;
				}
				if (type != kRecord) {
					continue;
				}
				if (version != kRecordVersion) {
					logs::warn("progress: cosave record version {} is not supported; starting fresh", version);
					continue;
				}
				std::uint32_t count = 0;
				if (!a_intfc->ReadRecordData(&count, sizeof(count))) {
					continue;
				}
				std::size_t resolved = 0;
				for (std::uint32_t i = 0; i < count; ++i) {
					Orphan        e;
					std::uint16_t len = 0;
					if (!a_intfc->ReadRecordData(&len, sizeof(len))) {
						logs::error("progress: the cosave record ends early: {} of {} spell(s) read, the rest start at Lv.0", i, count);
						break;
					}
					e.plugin.resize(len);
					if (!a_intfc->ReadRecordData(e.plugin.data(), len) ||
						!a_intfc->ReadRecordData(&e.local, sizeof(e.local)) ||
						!a_intfc->ReadRecordData(&e.level, sizeof(e.level)) ||
						!a_intfc->ReadRecordData(&e.xp, sizeof(e.xp))) {
						logs::error("progress: the cosave record ends early: {} of {} spell(s) read, the rest start at Lv.0", i, count);
						break;
					}
					auto* spell = RE::TESDataHandler::GetSingleton()->LookupForm<RE::SpellItem>(e.local, e.plugin);
					const auto it = spell ? g_spells.find(spell->GetFormID()) : g_spells.end();
					if (it != g_spells.end()) {
						it->second.progress = { e.level, e.xp };
						++resolved;
					} else {
						g_orphans.push_back(std::move(e));
					}
				}
				logs::info("progress: loaded {} spell(s), {} kept aside (plugin missing)", resolved, g_orphans.size());
			}
		}

		void on_revert(SKSE::SerializationInterface*)
		{
			{
				std::unique_lock lock(g_lock);
				for (auto& [id, info] : g_spells) {
					info.progress = {};
				}
				g_orphans.clear();
				drop_dynamic();
			}
			refresh_names();
		}
	}

	void on_data_loaded()
	{
		logs::info("progress: reading the spell list");
		std::unique_lock lock(g_lock);
		g_spells.clear();
		g_effectOwner.clear();
		const auto&       filters = config::get().excludedSpells;
		std::vector<bool> used(filters.size(), false);
		std::size_t       excluded = 0;
		for (auto* spell : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::SpellItem>()) {
			if (!spell || spell->GetSpellType() != RE::MagicSystem::SpellType::kSpell) {
				continue;
			}
			const char* name = spell->GetName();
			if (!name || !*name || spell->effects.empty()) {
				continue;
			}
			const auto* file = spell->GetFile(0);
			if (!file) {
				continue;  // made while playing: no stable identity to save
			}
			Info info;
			info.spell = spell;  // base name is read later, see ensure_base
			info.plugin = std::string(file->GetFilename());
			info.local = spell->GetLocalFormID();
			if (!filters.empty()) {
				if (const int by = core::spell_filter_match(filters, info.plugin, info.local, editor_id(spell), name); by >= 0) {
					used[static_cast<std::size_t>(by)] = true;
					++excluded;
					continue;  // not tracked: no level, no bonus, no new name; what the save holds for it is kept aside
				}
			}
			g_spells.emplace(spell->GetFormID(), std::move(info));
			for (const auto* effect : spell->effects) {
				if (effect) {
					g_effectOwner[effect] = { spell, spell->GetFormID() };
				}
			}
		}
		logs::info("progress: {} spell(s) can level", g_spells.size());
		if (!filters.empty()) {
			std::size_t known = 0;
			{
				std::lock_guard guard(g_editorLock);
				known = g_editorIDs.size();
			}
			logs::info("progress: {} spell(s) left out by ExcludedSpells ({} editor id(s) of spells were noted while the game loaded)", excluded, known);
			// A few real entries, so the spelling the list expects can be read off the log.
			int shown = 0;
			for (const auto& [id, info] : g_spells) {
				if (const auto editorID = editor_id(info.spell); !editorID.empty() && shown < 3) {
					logs::info("progress: an entry looks like  {}|{}  or  {}|0x{:X}  (that one is '{}')", info.plugin, editorID, info.plugin, info.local, info.spell->GetName());
					++shown;
				}
			}
			for (std::size_t i = 0; i < filters.size(); ++i) {
				if (!used[i]) {
					logs::warn("progress: ExcludedSpells entry '{}' fits no spell so far (check the spelling and the plugin's file name; a spell created while playing is named by its name)", filters[i].text);
				}
			}
		}
	}

	void install_editor_ids()
	{
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_SpellItem[0] };
		g_setEditorID = reinterpret_cast<SetEditorID_t>(vtable.write_vfunc(0x33, set_editor_id));
		logs::info("progress: noting the editor ids of spells as the game loads them");
	}

	void install_serialization()
	{
		const auto* serialization = SKSE::GetSerializationInterface();
		serialization->SetUniqueID(kUniqueId);
		serialization->SetSaveCallback(on_save);
		serialization->SetLoadCallback(on_load);
		serialization->SetRevertCallback(on_revert);
	}

	void refresh_names(bool a_favorites)
	{
		std::vector<Rename> renames;
		{
			std::unique_lock lock(g_lock);
			for (auto it = g_spells.begin(); it != g_spells.end();) {
				auto& info = it->second;
				if (!alive(info, it->first)) {
					// Its progress stays for the save, under its name, in case the spell is made again.
					if (info.progress.level > 0 || info.progress.xp > 0.0) {
						g_dynamicSaved[info.base] = info.progress;
					}
					forget_effects_of(info.spell);
					it = g_spells.erase(it);
					continue;
				}
				apply_name(info);
				if (a_favorites && !info.dynamic) {
					// A group filled before this plugin was installed knows the spell by its plain name.
					renames.push_back({ it->first, info.base, info.spell->GetName() });
				}
				++it;
			}
		}
		if (a_favorites) {
			queue_favorites(renames);
		}
	}

	void adopt_player_spells()
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		if (!pc) {
			return;
		}
		std::vector<RE::SpellItem*> fresh;
		{
			std::shared_lock lock(g_lock);
			for (auto* spell : pc->GetActorRuntimeData().addedSpells) {
				if (is_dynamic_spell(spell) && !find(spell)) {
					fresh.push_back(spell);
				}
			}
		}
		if (!fresh.empty()) {
			std::unique_lock lock(g_lock);
			for (auto* spell : fresh) {
				if (!find(spell)) {
					adopt(spell);
				}
			}
		}
	}

	bool tracked(const RE::SpellItem* a_spell)
	{
		if (!a_spell) {
			return false;
		}
		{
			std::shared_lock lock(g_lock);
			if (find(a_spell)) {
				return true;
			}
		}
		if (!is_dynamic_spell(a_spell)) {
			return false;
		}
		// A spell made while playing, seen for the first time (cast or hit with before the regular look at the player's spells).
		std::unique_lock lock(g_lock);
		return find(a_spell) || adopt(const_cast<RE::SpellItem*>(a_spell));
	}

	std::uint32_t level_of(const RE::SpellItem* a_spell)
	{
		if (!a_spell) {
			return 0;
		}
		std::shared_lock lock(g_lock);
		const auto*      info = find(a_spell);
		return info ? effective_level(*info) : 0;
	}

	double cost_factor(const RE::SpellItem* a_spell)
	{
		return core::cost_factor(config::get(), level_of(a_spell));
	}

	double magnitude_factor(const RE::SpellItem* a_spell)
	{
		return core::magnitude_factor(config::get(), level_of(a_spell));
	}

	double duration_factor(const RE::SpellItem* a_spell)
	{
		const auto& c = config::get();
		if (!a_spell || c.durationSchools.empty()) {
			return 1.0;
		}
		int school = -1;
		switch (a_spell->GetAssociatedSkill()) {
		case RE::ActorValue::kAlteration: school = core::kAlteration; break;
		case RE::ActorValue::kConjuration: school = core::kConjuration; break;
		case RE::ActorValue::kDestruction: school = core::kDestruction; break;
		case RE::ActorValue::kIllusion: school = core::kIllusion; break;
		case RE::ActorValue::kRestoration: school = core::kRestoration; break;
		default: break;
		}
		if (!c.durationSchools.contains(school)) {
			return 1.0;
		}
		return core::duration_factor(c, level_of(a_spell));
	}

	void add_xp(RE::SpellItem* a_spell, double a_xp)
	{
		if (!a_spell || a_xp <= 0.0) {
			return;
		}
		const auto&   c = config::get();
		std::uint32_t before = 0;
		std::uint32_t after = 0;
		std::string         base;
		std::vector<Rename> renames;
		{
			std::unique_lock lock(g_lock);
			auto*            found = find(a_spell);
			if (!found) {
				return;
			}
			auto& info = *found;
			ensure_base(info);
			before = info.progress.level;
			core::add_xp(c, info.progress, a_xp);
			after = info.progress.level;
			// Concentration spells report every frame; only log the lines that matter.
			if (c.verbose && (after != before || a_xp >= 0.2)) {
				logs::info("progress: {} +{:.3f} xp -> Lv.{} ({:.1f}/{:.1f})", info.base, a_xp * std::fabs(c.xpSpeed), after, info.progress.xp, core::xp_needed(c, after));
			}
			if (after != before) {
				apply_name(info, &renames);
				base = info.base;
			}
		}
		queue_favorites(renames);

		if (core::should_toast(c, before, after)) {
			const auto text = std::format("{} reached Lv. {}", base, after);
			RE::SendHUDMessage::ShowHUDMessage(text.c_str());
		}
	}

	const RE::SpellItem* spell_of_effect(const RE::Effect* a_effect)
	{
		std::shared_lock lock(g_lock);
		const auto       it = g_effectOwner.find(a_effect);
		if (it == g_effectOwner.end()) {
			return nullptr;
		}
		// A created spell may have been taken apart since, and its effect's address handed to something else.
		if (it->second.id >= 0xFF000000 && RE::TESForm::LookupByID(it->second.id) != it->second.spell) {
			return nullptr;
		}
		return it->second.spell;
	}

	std::string xp_line(const RE::SpellItem* a_spell)
	{
		if (!a_spell) {
			return {};
		}
		std::shared_lock lock(g_lock);
		const auto*      info = find(a_spell);
		return info ? core::xp_line(config::get(), info->progress) : std::string{};
	}

	bool debug_set(const RE::SpellItem* a_spell, std::uint32_t a_level, double a_xp)
	{
		std::unique_lock lock(g_lock);
		const auto       it = a_spell ? g_spells.find(a_spell->GetFormID()) : g_spells.end();
		if (it == g_spells.end()) {
			return false;
		}
		it->second.progress = { a_level, a_xp };
		apply_name(it->second);
		return true;
	}

	bool debug_get(const RE::SpellItem* a_spell, std::uint32_t& a_level, double& a_xp)
	{
		std::shared_lock lock(g_lock);
		const auto       it = a_spell ? g_spells.find(a_spell->GetFormID()) : g_spells.end();
		if (it == g_spells.end()) {
			return false;
		}
		a_level = it->second.progress.level;
		a_xp = it->second.progress.xp;
		return true;
	}

	std::vector<RE::SpellItem*> sample_spells(std::size_t a_max)
	{
		std::shared_lock            lock(g_lock);
		std::vector<RE::SpellItem*> out;
		for (const auto& [id, info] : g_spells) {
			if (out.size() >= a_max) {
				break;
			}
			if (!info.dynamic) {
				out.push_back(info.spell);
			}
		}
		return out;
	}
}
