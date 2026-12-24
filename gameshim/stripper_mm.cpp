/** vim: set ts=4 sw=4 et tw=99:
 *
 * === Stripper for Metamod:Source ===
 * Copyright (C) 2005-2009 David "BAILOPAN" Anderson
 * No warranties of any kind.
 * Based on the original concept of Stripper2 by botman
 *
 * License: see LICENSE.TXT
 * ===================================
 */

#include <stdio.h>
#include <stddef.h>
#ifdef WIN32
#include <windows.h>
#define snprintf _snprintf
#define vsnprintf _vsnprintf
#endif
#include "stripper_mm.h"
#if METAMOD_PLAPI_VERSION >= 18
#include <khook.hpp>
#endif
#include "intercom.h"
#include "icommandline.h"
#include <stripper_version_auto.h>

#if METAMOD_PLAPI_VERSION < 18
using namespace SourceHook;
#endif

StripperPlugin g_Plugin;

PLUGIN_EXPOSE(StripperPlugin, g_Plugin);

static IVEngineServer *engine = NULL;
static IServerGameDLL *server = NULL;
static IServerGameClients* clients = NULL;
static bool disable_jit = false;
static bool map_exact_match = false;
static std::string g_mapname;
static stripper_core_t stripper_core;
static char game_path[256];
static char stripper_path[256];
static char stripper_cfg_path[256];

#if METAMOD_PLAPI_VERSION < 18
SH_DECL_HOOK0(IVEngineServer, GetMapEntitiesString, SH_NOATTRIB, 0, const char *);
SH_DECL_HOOK6(IServerGameDLL, LevelInit, SH_NOATTRIB, 0, bool, char const *, char const *, char const *, char const *, bool, bool);
SH_DECL_HOOK1_void(IServerGameClients, SetCommandClient, SH_NOATTRIB, 0, int);
#else
static KHook::Virtual<IVEngineServer, const char *> g_HookGetMapEntitiesString(&IVEngineServer::GetMapEntitiesString, GetMapEntitiesString_handler, nullptr);
static KHook::Virtual<IServerGameDLL, bool, char const *, char const *, char const *, char const *, bool, bool> g_HookLevelInit(&IServerGameDLL::LevelInit, LevelInit_handler, nullptr);
#endif

#if !defined ORANGEBOX_BUILD
ICvar* g_pCVar = NULL;
#endif

ICvar*
GetICVar()
{
#if defined METAMOD_PLAPI_VERSION
#if SOURCE_ENGINE >= SE_ORANGEBOX
    return (ICvar *)((g_SMAPI->GetEngineFactory())(CVAR_INTERFACE_VERSION, NULL));
#else
    return (ICvar *)((g_SMAPI->GetEngineFactory())(VENGINE_CVAR_INTERFACE_VERSION, NULL));
#endif
#else
    return (ICvar *)((g_SMAPI->engineFactory())(VENGINE_CVAR_INTERFACE_VERSION, NULL));
#endif
}

#if defined WIN32
#define dlopen(x, y)    LoadLibrary(x)
#define dlclose(x)      FreeLibrary(x)
#define dlsym(x, y)     GetProcAddress(x, y)
typedef HMODULE			LibraryHandle;
#else
typedef void *			LibraryHandle;
#endif

static LibraryHandle stripper_lib;

#if METAMOD_PLAPI_VERSION < 18
static void
SetCommandClient(int client);
#else
static KHook::Return<void> SetCommandClient(IServerGameClients *pClients, int client);
static KHook::Virtual<IServerGameClients, void, int> g_HookSetCommandClient(&IServerGameClients::SetCommandClient, SetCommandClient, nullptr);
#endif

static void
log_message(const char* fmt, ...)
{
    va_list ap;
    char buffer[1024];

    va_start(ap, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, ap);
    va_end(ap);

    buffer[sizeof(buffer) - 1] = '\0';

    g_SMAPI->LogMsg(g_PLAPI, "%s", buffer);
}

static void
path_format(char* buffer, size_t maxlength, const char* fmt, ...)
{
    va_list ap;
    char new_buffer[1024];

    va_start(ap, fmt);
    vsnprintf(new_buffer, sizeof(new_buffer), fmt, ap);
    va_end(ap);

    new_buffer[sizeof(new_buffer) - 1] = '\0';

    g_SMAPI->PathFormat(buffer, maxlength, "%s", new_buffer);
}

void
get_map_display_name(const char* mapName, char* mapDisplay, size_t maxlen)
{
    // Just copy the string, at least for TF2 the map name will always be
    // something that looks like this even when the entry in mapcycle
    // doesn't have the map name
    // workshop/ctf_convoy_v2.ugc483740681

    snprintf(mapDisplay, maxlen, "%s", mapName);

    // See CHalfLife2::GetMapDisplayName in SM
    char* pos;
    if ((pos = strrchr(mapDisplay, '/')) != NULL || (pos = strrchr(mapDisplay, '\\')) != NULL)
    {
        snprintf(mapDisplay, maxlen, "%s", &pos[1]);
    }

    if ((pos = strstr(mapDisplay, ".ugc")) != NULL)
    {
        pos[0] = '\0';
    }
}

void get_map_name(char* buffer, size_t maxlen)
{
    get_map_display_name(STRING(g_SMAPI->GetCGlobals()->mapname), buffer, maxlen);
}

bool should_disable_jit()
{
    return disable_jit;
}

bool map_config_exact_match()
{
    return map_exact_match;
}

static stripper_game_t stripper_game =
{
    NULL,
    NULL,
    NULL,
    log_message,
    path_format,
    get_map_name,
    should_disable_jit,
    map_config_exact_match
};

ConVar cvar_stripper_cfg_path("stripper_cfg_path", "addons/stripper", FCVAR_NONE, "Stripper Config Path");

ConVar stripper_curfile("stripper_current_file", "", FCVAR_SPONLY | FCVAR_NOTIFY, "Stripper for current map");

ConVar stripper_nextfile("stripper_next_file", "", FCVAR_PROTECTED | FCVAR_SPONLY, "Stripper for next map");

ConVar stripper_lowercase("stripper_file_lowercase", "0", FCVAR_NONE, "Load stripper configs in lowercase");

ConVar stripper_jit_disable("stripper_jit_disable", "0", FCVAR_NONE, "Disable JIT compilation for Regex patterns in Stripper (set via command line)");

ConVar stripper_exact_match("stripper_exact_match", "0", FCVAR_NONE, "Load map configs only on an exact match of the map name (set via command line)");

#if SOURCE_ENGINE >= SE_ORANGEBOX
void stripper_cfg_path_changed(IConVar *var, const char *pOldValue, float flOldValue)
#else
void stripper_cfg_path_changed(ConVar *var, const char *pOldValue)
#endif
{
    strncpy(stripper_cfg_path, cvar_stripper_cfg_path.GetString(), sizeof(stripper_cfg_path));
}

bool
StripperPlugin::Load(PluginId id, ISmmAPI *ismm, char *error, size_t maxlen, bool late)
{
    PLUGIN_SAVEVARS();

#if defined METAMOD_PLAPI_VERSION
    GET_V_IFACE_ANY(GetServerFactory, server, IServerGameDLL, INTERFACEVERSION_SERVERGAMEDLL);
#if SOURCE_ENGINE == SE_SDK2013
    // Shim to avoid hooking shims
    engine = (IVEngineServer *)ismm->GetEngineFactory()("VEngineServer023", nullptr);
    if (!engine)
    {
        engine = (IVEngineServer *)ismm->GetEngineFactory()("VEngineServer022", nullptr);
        if (!engine)
        {
            engine = (IVEngineServer *)ismm->GetEngineFactory()("VEngineServer021", nullptr);
            if (!engine)
            {
                if (error && maxlen)
                {
                    ismm->Format(error, maxlen, "Could not find interface: VEngineServer023 or VEngineServer022 or VEngineServer021");
                }
                return false;
            }
        }
    }
#else
    GET_V_IFACE_CURRENT(GetEngineFactory, engine, IVEngineServer, INTERFACEVERSION_VENGINESERVER);
#endif
    GET_V_IFACE_ANY(GetServerFactory, clients, IServerGameClients, INTERFACEVERSION_SERVERGAMECLIENTS);
#else
    GET_V_IFACE_ANY(serverFactory, server, IServerGameDLL, INTERFACEVERSION_SERVERGAMEDLL);
    GET_V_IFACE_CURRENT(engineFactory, engine, IVEngineServer, INTERFACEVERSION_VENGINESERVER);
    GET_V_IFACE_ANY(serverFactory, clients, IServerGameClients, INTERFACEVERSION_SERVERGAMECLIENTS);
#endif

    engine->GetGameDir(game_path, sizeof(game_path));
    stripper_game.game_path = game_path;
    stripper_game.stripper_path = "addons/stripper";
    stripper_game.stripper_cfg_path = stripper_cfg_path;
    strncpy(stripper_cfg_path, cvar_stripper_cfg_path.GetString(), sizeof(stripper_cfg_path));

    cvar_stripper_cfg_path.InstallChangeCallback( stripper_cfg_path_changed );

#if SOURCE_ENGINE==SE_DARKMESSIAH
    ICvar* cvar = GetICVar();
    const char* temp = (cvar == NULL) ? NULL : cvar->GetCommandLineValue("+stripper_path");
#else
    const char* temp = CommandLine()->ParmValue("+stripper_path");
#endif
    if (temp != NULL && temp[0] != '\0')
    {
        g_SMAPI->PathFormat(stripper_path, sizeof(stripper_path), "%s", temp);
        stripper_game.stripper_path = stripper_path;
    }

#if SOURCE_ENGINE==SE_DARKMESSIAH
    const char* jit_disable_value = (cvar == NULL) ? NULL : cvar->GetCommandLineValue("+stripper_jit_disable");
#else
    const char* jit_disable_value = CommandLine()->ParmValue("+stripper_jit_disable");
#endif
    if (jit_disable_value != NULL && jit_disable_value[0] != '\0')
    {
        disable_jit = strcmp(jit_disable_value, "1") == 0;
    }

    // This is evaluated on plugin load since server.cfg is executed after the level init handler.
    // And I made it so you cannot change it afterward since if you change it in server.cfg, the
    // change is not reflected on the next map as the cvar change callback is triggered after
    // server.cfg gets executed so it gets messy.
#if SOURCE_ENGINE==SE_DARKMESSIAH
    const char* exact_match_value = (cvar == NULL) ? NULL : cvar->GetCommandLineValue("+stripper_exact_match");
#else
    const char* exact_match_value = CommandLine()->ParmValue("+stripper_exact_match");
#endif
    if (exact_match_value != NULL && exact_match_value[0] != '\0')
    {
        map_exact_match = strcmp(exact_match_value, "1") == 0;
    }

#if defined __linux__
#define PLATFORM_EXT    ".so"
#elif defined __APPLE__
#define PLATFORM_EXT    ".dylib"
#else
#define PLATFORM_EXT    ".dll"
#endif

#if !defined PLATFORM_64BITS
    char path[256];
    g_SMAPI->PathFormat(path,
            sizeof(path),
            "%s/%s/bin/stripper.core" PLATFORM_EXT,
            game_path,
            stripper_game.stripper_path);
#else
    char path[256];
    g_SMAPI->PathFormat(path,
            sizeof(path),
            "%s/%s/bin/x64/stripper.core" PLATFORM_EXT,
            game_path,
            stripper_game.stripper_path);
#endif

#undef PLATFORM_EXT

    stripper_lib = dlopen(path, RTLD_NOW);
    if (stripper_lib == NULL)
    {
#if defined __linux__ || defined __APPLE__
        snprintf(error, maxlen, "%s", dlerror());
#elif defined WIN32
        DWORD dw = GetLastError();
        if (FormatMessageA(
                FORMAT_MESSAGE_FROM_SYSTEM|FORMAT_MESSAGE_IGNORE_INSERTS,
                NULL,
                dw,
                MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                error,
                maxlen,
                NULL) == 0)
        {
            _snprintf(error, maxlen, "Unknown error: %d", dw);
            error[maxlen - 1] = '\0';
        }
#endif
        return false;
    }

    STRIPPER_LOAD stripper_load = (STRIPPER_LOAD)dlsym(stripper_lib, "LoadStripper");
    if (stripper_load == NULL)
    {
        dlclose(stripper_lib);
        stripper_load = NULL;
        snprintf(error, maxlen, "Could not find LoadStripper function");
        error[maxlen - 1] = '\0';
        return false;
    }

    stripper_load(&stripper_game, &stripper_core);

#if METAMOD_PLAPI_VERSION < 18
    SH_ADD_HOOK_STATICFUNC(IVEngineServer, GetMapEntitiesString, engine, GetMapEntitiesString_handler, false);
    SH_ADD_HOOK_STATICFUNC(IServerGameDLL, LevelInit, server, LevelInit_handler, false);
    SH_ADD_HOOK_STATICFUNC(IServerGameClients, SetCommandClient, clients, SetCommandClient, false);
#else
    g_HookGetMapEntitiesString.Add(engine);
    g_HookLevelInit.Add(server);
    g_HookSetCommandClient.Add(clients);
#endif

#if SOURCE_ENGINE >= SE_ORANGEBOX
    g_pCVar = GetICVar();
    ConVar_Register(0, this);
#else
    ConCommandBaseMgr::OneTimeInit(this);
#endif

    return true;
}

bool
StripperPlugin::Unload(char *error, size_t maxlen)
{
#if METAMOD_PLAPI_VERSION < 18
    SH_REMOVE_HOOK_STATICFUNC(IVEngineServer, GetMapEntitiesString, engine, GetMapEntitiesString_handler, false);
    SH_REMOVE_HOOK_STATICFUNC(IServerGameDLL, LevelInit, server, LevelInit_handler, false);
    SH_REMOVE_HOOK_STATICFUNC(IServerGameClients, SetCommandClient, clients, SetCommandClient, false);
#else
    g_HookGetMapEntitiesString.Remove(engine);
    g_HookLevelInit.Remove(server);
    g_HookSetCommandClient.Remove(clients);
#endif
    stripper_core.unload();
    dlclose(stripper_lib);
    stripper_lib = NULL;

    return true;
}

#if METAMOD_PLAPI_VERSION < 18
const char*
GetMapEntitiesString_handler()
#else
KHook::Return<const char *>
GetMapEntitiesString_handler(IVEngineServer *pEngine)
#endif
{
#if METAMOD_PLAPI_VERSION < 18
    RETURN_META_VALUE(MRES_SUPERCEDE, stripper_core.ent_string());
#else
    return { KHook::Action::Supersede, stripper_core.ent_string() };
#endif
}

#if METAMOD_PLAPI_VERSION < 18
bool
LevelInit_handler(char const *pMapName, char const *pMapEntities, char const *c, char const *d, bool e, bool f)
#else
KHook::Return<bool>
LevelInit_handler(IServerGameDLL *pServer, char const *pMapName, char const *pMapEntities, char const *c, char const *d, bool e, bool f)
#endif
{
    char mapDisplay[128];
    get_map_display_name(pMapName, mapDisplay, sizeof(mapDisplay));
    if (strlen(stripper_nextfile.GetString()) > 0) {
        g_mapname.assign(stripper_nextfile.GetString());
        log_message("Loading %s for map \"%s\"", g_mapname.c_str(), mapDisplay);
    } else if (stripper_lowercase.GetInt()) {
        char* name = UTIL_ToLowerCase(mapDisplay);
        g_mapname.assign(name);
        delete[] name;
    } else {
        g_mapname.assign(mapDisplay);
    }

    stripper_nextfile.SetValue("");
    stripper_curfile.SetValue(g_mapname.c_str());

    const char *ents = stripper_core.parse_map(g_mapname.c_str(), pMapEntities);
#if METAMOD_PLAPI_VERSION < 18
    RETURN_META_VALUE_NEWPARAMS(MRES_IGNORED, true, &IServerGameDLL::LevelInit, (pMapName, ents, c, d, e, f));
#else
    return KHook::Recall(&IServerGameDLL::LevelInit, KHook::Return<bool>{ KHook::Action::Ignore, true }, pServer, pMapName, ents, c, d, e, f);
#endif
}

char*
UTIL_ToLowerCase(const char *str)
{
    size_t len = strlen(str);
    char *buffer = new char[len + 1];
    for (size_t i = 0; i < len; i++)
    {
        if (str[i] >= 'A' && str[i] <= 'Z')
            buffer[i] = str[i] - ('A' - 'a');
        else
            buffer[i] = str[i];
    }
    buffer[len] = '\0';
    return buffer;
}

bool
StripperPlugin::Pause(char *error, size_t maxlen)
{
    return true;
}

bool
StripperPlugin::Unpause(char *error, size_t maxlen)
{
    return true;
}

void
StripperPlugin::AllPluginsLoaded()
{
}

const char*
StripperPlugin::GetAuthor()
{
    return "BAILOPAN";
}

const char*
StripperPlugin::GetName()
{
    return "Stripper";
}

const char*
StripperPlugin::GetDescription()
{
    return "Strips/Adds Map Entities";
}

const char*
StripperPlugin::GetURL()
{
    return "http://www.bailopan.net/";
}

const char*
StripperPlugin::GetLicense()
{
    return "GPL v3";
}

const char*
StripperPlugin::GetVersion()
{
    return STRIPPER_FULL_VERSION;
}

const char*
StripperPlugin::GetDate()
{
    return __DATE__;
}

const char*
StripperPlugin::GetLogTag()
{
    return "STRIPPER";
}

bool
StripperPlugin::RegisterConCommandBase(ConCommandBase *pVar)
{
    return META_REGCVAR(pVar);
}

static int last_command_client = 1;

#if METAMOD_PLAPI_VERSION < 18
static void
SetCommandClient(int client)
#else
static KHook::Return<void>
SetCommandClient(IServerGameClients *pClients, int client)
#endif
{
    last_command_client = client;
#if METAMOD_PLAPI_VERSION < 18
    RETURN_META(MRES_IGNORED);
#else
    return { KHook::Action::Ignore };
#endif
}

ConVar stripper_version("stripper_version", STRIPPER_FULL_VERSION, FCVAR_SPONLY | FCVAR_NOTIFY, "Stripper Version");

CON_COMMAND(stripper_dump, "Dumps the map entity list to a file")
{
    if (last_command_client != -1)
        return;

    stripper_core.command_dump();
}

