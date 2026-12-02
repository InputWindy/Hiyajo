/// @file
/// @brief `LuaScript.dll` — the Lua 5.4.7 + sol2 language backend for `IScriptLanguage`.
///
/// This is the ONLY translation unit in MahoV2 that includes `<lua.h>` / `<sol/sol.hpp>`, and the Lua
/// sources are compiled into a PRIVATE static library (`lua`) linked only into this DLL, so neither the
/// headers nor a `.lib` ever leak to `Script.dll`, to a project plugin or to a sample.
///
/// Design points that are load-bearing (each one is a real bug avoided):
///   - **UTF-8 paths.** `sol::state::safe_script_file` funnels the path through `fopen`, which on MSVC
///     interprets a narrow path in the ANSI code page -- a workspace under `...\书架\...` then simply
///     fails to open. Every file is therefore read into a byte buffer through
///     `std::filesystem::path(char8_t...)` (wide `CreateFile` underneath) and executed with
///     `safe_script(bytes, chunkname)`, so a Chinese path works like any other.
///   - **Slot table, not `new sol::object`.** `LoadModule`/`ReloadModule` keep their value in a
///     generational slot (`FScriptHandle{Index, Generation}`); releasing a slot bumps the generation, so
///     a stale handle is rejected instead of dereferencing recycled memory, and no module ever `delete`s
///     another module's object.
///   - **Sandboxed libraries.** Only `base/package/coroutine/string/table/math/utf8` are opened:
///     `os`/`io`/`debug` stay closed so a script cannot `os.execute` its way out, and `print` is
///     redirected into `MAHO_LOG_INFO("Lua", ...)` so script output lands in the engine log.
///   - **No exception escapes.** Every entry point goes through `safe_script` /
///     `sol::protected_function` with `sol::script_pass_on_error` and reports `ErrorMessage` verbatim.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Script/IScript.h>
#include <VFS/IVFS.h>

#if defined(_MSC_VER)
#	pragma warning(push, 0) // sol2 is third-party: its /W4 noise must never reach the engine's 0-warning bar
#endif
#define SOL_ALL_SAFETIES_ON 1
#include <sol/sol.hpp>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

namespace fs = std::filesystem;

/// @brief Builds a `std::filesystem::path` from UTF-8 bytes (never from the ANSI code page).
[[nodiscard]] fs::path PathFromUtf8(std::string_view Utf8)
{
	const std::u8string Bytes(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size());
	return fs::path(Bytes);
}

/// @brief Converts a path back into UTF-8 bytes (for `package.path`, logs and error messages).
[[nodiscard]] std::string PathToUtf8(const fs::path& Path)
{
	const std::u8string Bytes = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
}

/// @brief Reads a whole file into `OutBytes` through the wide-character path overload.
[[nodiscard]] bool ReadFileBytes(const fs::path& Path, std::string& OutBytes)
{
	std::ifstream Stream(Path, std::ios::binary);
	if (!Stream)
	{
		return false;
	}
	OutBytes.assign(std::istreambuf_iterator<char>(Stream), std::istreambuf_iterator<char>());
	return !Stream.bad();
}

[[nodiscard]] std::string MakeBindingKey(std::string_view ModuleName, std::string_view FunctionName)
{
	std::string Key;
	Key.reserve(ModuleName.size() + FunctionName.size() + 1u);
	Key.append(ModuleName);
	Key.push_back('\x1F');
	Key.append(FunctionName);
	return Key;
}

/// @brief Converts one Lua value (by absolute stack index) into the language-agnostic value ABI.
[[nodiscard]] Maho::FScriptValue FromLua(lua_State* Lua, int Index)
{
	switch (lua_type(Lua, Index))
	{
	case LUA_TBOOLEAN:
		return Maho::FScriptValue::MakeBool(lua_toboolean(Lua, Index) != 0);
	case LUA_TNUMBER:
		if (lua_isinteger(Lua, Index) != 0)
		{
			return Maho::FScriptValue::MakeInt(static_cast<std::int64_t>(lua_tointeger(Lua, Index)));
		}
		return Maho::FScriptValue::MakeDouble(static_cast<double>(lua_tonumber(Lua, Index)));
	case LUA_TSTRING:
	{
		std::size_t Length = 0;
		const char* Text   = lua_tolstring(Lua, Index, &Length);
		return Maho::FScriptValue::MakeString(Text != nullptr ? std::string_view(Text, Length) : std::string_view{});
	}
	default:
		return Maho::FScriptValue::MakeNil();
	}
}

/// @brief Converts one `FScriptValue` into a Lua value sol2 can hand back to the VM.
[[nodiscard]] sol::object ToLua(sol::state_view Lua, const Maho::FScriptValue& Value)
{
	switch (Value.Type)
	{
	case Maho::EScriptValueType::Bool:
		return sol::make_object(Lua, Value.BoolValue);
	case Maho::EScriptValueType::Int64:
		return sol::make_object(Lua, static_cast<lua_Integer>(Value.IntValue));
	case Maho::EScriptValueType::Double:
		return sol::make_object(Lua, Value.DoubleValue);
	case Maho::EScriptValueType::String:
		return sol::make_object(Lua, Value.StringValue);
	case Maho::EScriptValueType::Nil:
	default:
		// A default-constructed `sol::object` is a state-less nil reference: pushing it emits Lua `nil`.
		// (Building it through `make_object` would push a registry reference we do not need.)
		return sol::object{};
	}
}

/// @brief One generational module slot (the storage behind `FScriptHandle`).
struct FModuleSlot
{
	sol::object   Object;
	std::uint32_t Generation = 1;
	bool          bUsed      = false;
};

/// @brief One native binding owned by this backend (mirror of the service's cache entry).
struct FNativeBinding
{
	std::string            ModuleName;
	std::string            FunctionName;
	Maho::FScriptNativeFn  Function;
};

/// @brief Everything that must not outlive the `lua_State`.
///
/// Member order is load-bearing: `Lua` is declared FIRST, so it is destroyed LAST -- the slot objects
/// and native bindings release their Lua registry references while the state is still alive.
struct FImpl
{
	sol::state                                      Lua;
	std::vector<FModuleSlot>                        Slots;
	std::vector<std::uint32_t>                      FreeSlots;
	std::unordered_map<std::string, FNativeBinding> Bindings;
};

class FLuaScriptModule final
	: public Maho::IModule
	, public Maho::IScriptLanguage
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override
	{
		(void)Context;
		Maho::IScriptService* Service = Maho::GetScriptService();
		if (Service == nullptr)
		{
			// `Script` is a declared dependency, so this only happens when the module was loaded by hand.
			MAHO_LOG_ERROR("LuaScript", "Script service is absent; LuaScript.dll cannot start");
			return false;
		}
		if (!Service->RegisterLanguage(this))
		{
			MAHO_LOG_ERROR("LuaScript", "language backend 'Lua' failed to register");
			return false;
		}
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		(void)Context;
		// Unregister FIRST: the service must never be able to reach a backend that is tearing down.
		if (Maho::IScriptService* Service = Maho::GetScriptService())
		{
			(void)Service->UnregisterLanguage(this);
		}
		ShutdownVm();
	}

	// ── IScriptLanguage: identity / lifecycle ────────────────────────────────────────────────
	[[nodiscard]] std::string_view GetName() const override { return "Lua"; }

	bool Initialize(std::string_view InScriptsDirectory) override
	{
		if (Impl != nullptr)
		{
			return true;
		}

		ScriptsDirectory = InScriptsDirectory.empty() ? std::string("Scripts") : std::string(InScriptsDirectory);

		Impl = std::make_unique<FImpl>();
		Impl->Lua.open_libraries(
			sol::lib::base,
			sol::lib::package,
			sol::lib::coroutine,
			sol::lib::string,
			sol::lib::table,
			sol::lib::math,
			sol::lib::utf8); // deliberately NOT os / io / debug: the sandbox stays a sandbox

		InstallPrintRedirect();

		// `require` must resolve relative module names against the SAME directory `LoadModule` uses.
		// Paths go in as UTF-8 text (Lua is byte-oriented), so a workspace under a Chinese path works.
		const fs::path Root      = PathFromUtf8(ScriptsDirectory);
		const std::string Pattern = PathToUtf8(Root / "?.lua");
		const std::string PatternInit = PathToUtf8(Root / "?" / "init.lua");
		Impl->Lua["package"]["path"] = Pattern + ";" + PatternInit;

		// No directory is created here on purpose: a backend must not litter the working directory of
		// every process that installs it. A caller that loads by RELATIVE path owns the directory (the
		// Sandbox / editor tests create their own `Saved/...` trees before writing a `.lua` file).

		bInitialized = true;

		// Bind whatever was registered while no VM existed (the service may have replayed before us).
		RebindAllNatives();

		MAHO_LOG_INFO("LuaScript", "Lua 5.4 backend initialized (scripts='{}', sandbox libs: "
			"base/package/coroutine/string/table/math/utf8)", ScriptsDirectory);
		return true;
	}

	void Shutdown() override
	{
		ShutdownVm();
	}

	[[nodiscard]] bool IsInitialized() const override { return bInitialized; }

	// ── IScriptLanguage: execution ───────────────────────────────────────────────────────────
	Maho::FScriptCallResult ExecuteString(std::string_view Code, std::string_view ChunkName) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}

		const std::string Name = ChunkName.empty() ? std::string("maho_chunk") : std::string(ChunkName);
		sol::protected_function_result Result =
			Impl->Lua.safe_script(Code, sol::script_pass_on_error, Name);
		return ResultToCallResult(Result, Name);
	}

	Maho::FScriptCallResult ExecuteFile(std::string_view VirtualOrPhysicalPath) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}

		std::string Chunk;
		std::string Source;
		if (!ReadScriptSource(VirtualOrPhysicalPath, Chunk, Source))
		{
			return Maho::FScriptCallResult::Failure("cannot read script file '" + Chunk + "'");
		}

		sol::protected_function_result Result =
			Impl->Lua.safe_script(Source, sol::script_pass_on_error, Chunk);
		return ResultToCallResult(Result, Chunk);
	}

	Maho::FScriptHandle LoadModule(std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			SetError(OutError, "Lua backend is not initialized");
			return {};
		}

		std::string Chunk;
		std::string Source;
		if (!ReadScriptSource(VirtualOrPhysicalPath, Chunk, Source))
		{
			SetError(OutError, "cannot read script module '" + Chunk + "'");
			return {};
		}
		return ExecuteModuleSource(Source, Chunk, OutError);
	}

	Maho::FScriptHandle LoadModuleFromString(std::string_view Code, std::string_view ChunkName,
		std::string* OutError = nullptr) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			SetError(OutError, "Lua backend is not initialized");
			return {};
		}
		const std::string Name = ChunkName.empty() ? std::string("maho_module") : std::string(ChunkName);
		return ExecuteModuleSource(std::string(Code), Name, OutError);
	}

	bool ReloadModule(Maho::FScriptHandle Handle, std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			SetError(OutError, "Lua backend is not initialized");
			return false;
		}
		FModuleSlot* Slot = ResolveSlot(Handle);
		if (Slot == nullptr)
		{
			SetError(OutError, "ReloadModule: stale script handle");
			return false;
		}

		std::string Chunk;
		std::string Source;
		if (!ReadScriptSource(VirtualOrPhysicalPath, Chunk, Source))
		{
			SetError(OutError, "cannot read script module '" + Chunk + "'");
			return false;
		}

		sol::protected_function_result Result =
			Impl->Lua.safe_script(Source, sol::script_pass_on_error, Chunk);
		if (!Result.valid())
		{
			const sol::error Error = Result;
			SetError(OutError, Error.what());
			MAHO_LOG_ERROR("LuaScript", "ReloadModule('{}') failed: {}", Chunk, Error.what());
			return false;
		}
		if (Result.return_count() <= 0)
		{
			SetError(OutError, "script module '" + Chunk + "' returned no value");
			return false;
		}

		// IN-PLACE reload: the slot keeps its Index/Generation, so every outstanding `FScriptHandle`
		// keeps pointing at the same logical module while the code behind it is the new one.
		Slot->Object = Result.get<sol::object>();
		MAHO_LOG_INFO("LuaScript", "module hot-reloaded in place: '{}'", Chunk);
		return true;
	}

	bool ReleaseModule(Maho::FScriptHandle Handle) override
	{
		FModuleSlot* Slot = ResolveSlot(Handle);
		if (Slot == nullptr || Impl == nullptr)
		{
			return false;
		}
		Slot->Object = sol::object{};
		Slot->bUsed  = false;
		Slot->Generation += 1u; // invalidates every handle ever issued for this slot
		Impl->FreeSlots.push_back(Handle.Index);
		return true;
	}

	Maho::FScriptCallResult CallGlobal(std::string_view FunctionName,
		std::span<const Maho::FScriptValue> Args = {}) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}

		const std::string  Name = std::string(FunctionName);
		const sol::object  Entry = Impl->Lua[Name];
		if (Entry.get_type() != sol::type::function)
		{
			return Maho::FScriptCallResult::Failure("global function '" + Name + "' is not defined");
		}

		sol::protected_function Function = Entry.as<sol::protected_function>();
		const std::vector<sol::object> ArgObjects = MakeArguments(Args);
		sol::protected_function_result Result    = Function(sol::as_args(ArgObjects));
		return ResultToCallResult(Result, Name);
	}

	Maho::FScriptCallResult CallMethod(Maho::FScriptHandle Handle, std::string_view MethodName,
		std::span<const Maho::FScriptValue> Args = {}) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}
		FModuleSlot* Slot = ResolveSlot(Handle);
		if (Slot == nullptr)
		{
			return Maho::FScriptCallResult::Failure("CallMethod: stale script handle");
		}

		const std::string Name = std::string(MethodName);
		if (Slot->Object.get_type() != sol::type::table)
		{
			return Maho::FScriptCallResult::Failure("CallMethod: the module value is not a table");
		}

		sol::table         Table = Slot->Object.as<sol::table>();
		const sol::object  Entry = Table[Name];
		if (Entry.get_type() != sol::type::function)
		{
			return Maho::FScriptCallResult::Failure("method '" + Name + "' is not defined on the module");
		}

		sol::protected_function Function = Entry.as<sol::protected_function>();

		// Lua's colon convention: `Table:Method(Args...)` passes the table as the first argument (self),
		// which is what `function M:OnUpdate(Dt)` expects -- so a script never special-cases its driver.
		std::vector<sol::object> ArgObjects;
		ArgObjects.reserve(Args.size());
		for (const Maho::FScriptValue& Value : Args)
		{
			ArgObjects.push_back(ToLua(Impl->Lua, Value));
		}

		sol::protected_function_result Result = Function(Table, sol::as_args(ArgObjects));
		return ResultToCallResult(Result, Name);
	}

	// ── IScriptLanguage: native bindings ────────────────────────────────────────────────────
	bool RegisterNativeFunction(std::string_view ModuleName, std::string_view FunctionName,
		Maho::FScriptNativeFn Fn) override
	{
		if (FunctionName.empty() || !Fn)
		{
			return false;
		}

		FNativeBinding Binding;
		Binding.ModuleName   = std::string(ModuleName);
		Binding.FunctionName = std::string(FunctionName);
		Binding.Function     = std::move(Fn);

		if (Impl == nullptr)
		{
			// No VM yet: remember it, `Initialize` binds everything through `RebindAllNatives`.
			PendingBindings[MakeBindingKey(ModuleName, FunctionName)] = std::move(Binding);
			return false;
		}

		const std::string Key = MakeBindingKey(Binding.ModuleName, Binding.FunctionName);
		Impl->Bindings.insert_or_assign(Key, std::move(Binding));
		PublishBinding(Key, Impl->Bindings[Key]);
		return true;
	}

	void UnregisterNativeModule(std::string_view ModuleName) override
	{
		for (auto It = PendingBindings.begin(); It != PendingBindings.end();)
		{
			It = (It->second.ModuleName == ModuleName) ? PendingBindings.erase(It) : std::next(It);
		}

		if (Impl == nullptr)
		{
			return;
		}

		for (auto It = Impl->Bindings.begin(); It != Impl->Bindings.end();)
		{
			if (It->second.ModuleName != ModuleName)
			{
				++It;
				continue;
			}
			if (!ModuleName.empty())
			{
				// Drop the individual field, then the (now empty) table itself so nothing half-baked
				// stays reachable from a script after its owner plugin was uninstalled.
				const sol::object Existing = Impl->Lua[std::string(ModuleName)];
				if (Existing.get_type() == sol::type::table)
				{
					sol::table Table = Existing.as<sol::table>();
					Table[std::string(It->second.FunctionName)] = sol::lua_nil;
				}
			}
			else
			{
				Impl->Lua[std::string(It->second.FunctionName)] = sol::lua_nil;
			}
			It = Impl->Bindings.erase(It);
		}

		if (!ModuleName.empty())
		{
			const sol::object Existing = Impl->Lua[std::string(ModuleName)];
			if (Existing.get_type() == sol::type::table && Existing.as<sol::table>().size() == 0u)
			{
				Impl->Lua[std::string(ModuleName)] = sol::lua_nil;
			}
		}
	}

	void CollectGarbage() override
	{
		if (Impl != nullptr)
		{
			Impl->Lua.collect_garbage();
		}
	}

	[[nodiscard]] std::size_t GetLoadedModuleCount() const override
	{
		if (Impl == nullptr)
		{
			return 0;
		}
		std::size_t Count = 0;
		for (const FModuleSlot& Slot : Impl->Slots)
		{
			Count += Slot.bUsed ? 1u : 0u;
		}
		return Count;
	}

private:
	/// @brief The shared body of the two `Shutdown` entry points (module stage and language verb).
	void ShutdownVm()
	{
		if (Impl == nullptr)
		{
			bInitialized = false;
			return;
		}
		// `FImpl` is destroyed as a whole: its member order releases every `sol::object` / binding
		// reference BEFORE the `lua_State` closes (see the note on `FImpl`).
		Impl.reset();
		bInitialized = false;
	}

	// ── helpers ─────────────────────────────────────────────────────────────────────────────
	[[nodiscard]] fs::path ResolvePath(std::string_view VirtualOrPhysicalPath) const
	{
		const fs::path Given = PathFromUtf8(VirtualOrPhysicalPath);
		if (Given.is_absolute() || ScriptsDirectory.empty())
		{
			return Given;
		}
		return PathFromUtf8(ScriptsDirectory) / Given;
	}

	/// @brief Reads one script source: through the VFS for a `'/'`-rooted path when it is installed,
	///        otherwise through the OS at the resolved physical path.
	///
	/// `OutChunk` always names the source (it becomes Lua's chunk name and the error text), even when
	/// the read fails.
	[[nodiscard]] bool ReadScriptSource(std::string_view Requested, std::string& OutChunk,
		std::string& OutSource) const
	{
		OutChunk.assign(Requested);
		OutSource.clear();

		// The VFS is an OPTIONAL capability resolved at call time: without `VFS.dll` (or without a leading
		// '/') the very same string keeps the legacy physical resolution, so every pre-VFS script path --
		// including an absolute one -- behaves exactly as before.
		if (!Requested.empty() && Requested.front() == '/')
		{
			if (Maho::IVirtualFileSystem* Vfs = Maho::GetVFS())
			{
				// No file is written and nothing is extracted: the source comes straight out of the
				// mount table (a `.mpak` entry or a `Memory` store executes exactly like a loose file).
				return Vfs->ReadTextFile(Requested, OutSource);
			}
		}

		const fs::path Resolved = ResolvePath(Requested);
		OutChunk = PathToUtf8(Resolved);
		return ReadFileBytes(Resolved, OutSource);
	}

	static void SetError(std::string* OutError, std::string Message)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Message);
		}
	}

	/// @brief Turns a `protected_function_result` into the ABI result (never throws, never asserts).
	[[nodiscard]] Maho::FScriptCallResult ResultToCallResult(sol::protected_function_result& Result,
		std::string_view ChunkName) const
	{
		// `ChunkName` only ever reaches the log, and `MAHO_LOG_ERROR` compiles out in Shipping: the cast
		// keeps the Shipping build at the same 0-warning bar as Debug / Release.
		(void)ChunkName;
		if (!Result.valid())
		{
			const sol::error Error = Result;
			std::string       Text  = Error.what();
			if (Text.empty())
			{
				Text = "unknown Lua error";
			}
			MAHO_LOG_ERROR("LuaScript", "script '{}' failed: {}", ChunkName, Text);
			return Maho::FScriptCallResult::Failure(std::move(Text));
		}
		if (Result.return_count() <= 0)
		{
			return Maho::FScriptCallResult::Success();
		}
		return Maho::FScriptCallResult::Success(FromLua(Impl->Lua.lua_state(), Result.stack_index()));
	}

	[[nodiscard]] std::vector<sol::object> MakeArguments(std::span<const Maho::FScriptValue> Args) const
	{
		std::vector<sol::object> Objects;
		Objects.reserve(Args.size());
		for (const Maho::FScriptValue& Value : Args)
		{
			Objects.push_back(ToLua(Impl->Lua, Value));
		}
		return Objects;
	}

	/// @brief Executes module source and parks its top-level value in a fresh slot.
	[[nodiscard]] Maho::FScriptHandle ExecuteModuleSource(const std::string& Source, const std::string& Chunk,
		std::string* OutError)
	{
		sol::protected_function_result Result =
			Impl->Lua.safe_script(Source, sol::script_pass_on_error, Chunk);
		if (!Result.valid())
		{
			const sol::error Error = Result;
			SetError(OutError, Error.what());
			MAHO_LOG_ERROR("LuaScript", "module '{}' failed: {}", Chunk, Error.what());
			return {};
		}
		if (Result.return_count() <= 0)
		{
			SetError(OutError, "script module '" + Chunk + "' returned no value");
			return {};
		}
		return AcquireSlot(Result.get<sol::object>());
	}

	[[nodiscard]] Maho::FScriptHandle AcquireSlot(sol::object Object)
	{
		std::uint32_t Index = 0;
		if (!Impl->FreeSlots.empty())
		{
			Index = Impl->FreeSlots.back();
			Impl->FreeSlots.pop_back();
		}
		else
		{
			FModuleSlot Slot;
			Impl->Slots.push_back(std::move(Slot));
			Index = static_cast<std::uint32_t>(Impl->Slots.size());
		}

		FModuleSlot& Slot = Impl->Slots[static_cast<std::size_t>(Index - 1u)];
		Slot.Object       = std::move(Object);
		Slot.bUsed        = true;

		Maho::FScriptHandle Handle;
		Handle.Index      = Index;
		Handle.Generation = Slot.Generation;
		return Handle;
	}

	[[nodiscard]] FModuleSlot* ResolveSlot(Maho::FScriptHandle Handle)
	{
		if (Impl == nullptr || Handle.Index == 0)
		{
			return nullptr;
		}
		const std::size_t Index = static_cast<std::size_t>(Handle.Index - 1u);
		if (Index >= Impl->Slots.size())
		{
			return nullptr;
		}
		FModuleSlot& Slot = Impl->Slots[Index];
		if (!Slot.bUsed || Slot.Generation != Handle.Generation)
		{
			return nullptr;
		}
		return &Slot;
	}

	/// @brief Replaces Lua's `print` with the engine log (script output reaches the console / file).
	void InstallPrintRedirect()
	{
		Impl->Lua["print"] = [](sol::variadic_args Args)
		{
			lua_State* Lua      = Args.lua_state();
			const int  Count    = static_cast<int>(Args.size());
			const int  Base     = Args.stack_index();
			std::string Line;
			for (int Offset = 0; Offset < Count; ++Offset)
			{
				std::size_t Length = 0;
				const char* Text   = luaL_tolstring(Lua, Base + Offset, &Length);
				if (Offset != 0)
				{
					Line.push_back('\t');
				}
				if (Text != nullptr)
				{
					Line.append(Text, Length);
				}
				lua_pop(Lua, 1); // luaL_tolstring pushes the string it returned
			}
			MAHO_LOG_INFO("Lua", "{}", Line);
		};
	}

	void RebindAllNatives()
	{
		if (Impl == nullptr)
		{
			return;
		}
		for (auto& Entry : PendingBindings)
		{
			Impl->Bindings.insert_or_assign(Entry.first, std::move(Entry.second));
		}
		PendingBindings.clear();

		for (auto& Entry : Impl->Bindings)
		{
			PublishBinding(Entry.first, Entry.second);
		}
	}

	/// @brief Installs one binding into the live VM (`<Module>.<Function>`, or a global when empty).
	void PublishBinding(const std::string& Key, const FNativeBinding& Binding)
	{
		if (Impl == nullptr)
		{
			return;
		}

		// The closure is keyed by STRING, not by a captured pointer, so re-registering a name simply
		// rebinds it and `UnregisterNativeModule` can neutralise every closure it published.
		auto Caller = [this, Key](sol::variadic_args Args) -> sol::object
		{
			const auto It = Impl->Bindings.find(Key);
			if (It == Impl->Bindings.end() || !It->second.Function)
			{
				return sol::object{};
			}

			lua_State* Lua   = Args.lua_state();
			const int  Count = static_cast<int>(Args.size());
			const int  Base  = Args.stack_index();

			std::vector<Maho::FScriptValue> Values;
			Values.reserve(static_cast<std::size_t>(Count));
			for (int Offset = 0; Offset < Count; ++Offset)
			{
				Values.push_back(FromLua(Lua, Base + Offset));
			}

			Maho::FScriptValue Returned;
			try
			{
				Returned = It->second.Function(std::span<const Maho::FScriptValue>(Values.data(), Values.size()));
			}
			catch (const std::exception& Error)
			{
				// A C++ exception must never unwind through the Lua C stack.
				MAHO_LOG_ERROR("LuaScript", "native function '{}' threw: {}", It->second.FunctionName, Error.what());
				(void)Error; // the log above compiles out in Shipping
				return sol::object{};
			}
			catch (...)
			{
				MAHO_LOG_ERROR("LuaScript", "native function '{}' threw an unknown exception",
					It->second.FunctionName);
				return sol::object{};
			}
			return ToLua(Impl->Lua, Returned);
		};

		if (Binding.ModuleName.empty())
		{
			Impl->Lua[Binding.FunctionName] = Caller;
			return;
		}

		const sol::object Existing = Impl->Lua[Binding.ModuleName];
		sol::table Table = (Existing.get_type() == sol::type::table)
			? Existing.as<sol::table>()
			: Impl->Lua.create_named_table(Binding.ModuleName);
		Table[Binding.FunctionName] = Caller;
	}

	std::string                                      ScriptsDirectory;
	std::unordered_map<std::string, FNativeBinding>  PendingBindings;
	std::unique_ptr<FImpl>                           Impl;
	bool                                             bInitialized = false;
};

const char* const KLuaScriptDependencies[] = { "Script", "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FLuaScriptModule, "LuaScript", KLuaScriptDependencies)