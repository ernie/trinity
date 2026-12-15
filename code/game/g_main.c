// Copyright (C) 1999-2000 Id Software, Inc.
//

#include "g_local.h"
#include "bg_mode.h"

level_locals_t	level;

typedef struct {
	vmCvar_t	*vmCvar;
	const char	*cvarName;
	const char	*defaultString;
	int			cvarFlags;
	int			modificationCount;	// for tracking changes
	qboolean	trackChange;		// track this variable, and announce if changed
	qboolean	teamShader;			// track and if changed, update shader state
} cvarTable_t;

gentity_t		g_entities[MAX_GENTITIES];
gclient_t		g_clients[MAX_CLIENTS];

#define DECLARE_G_CVAR
	#include "g_cvar.h"
#undef DECLARE_G_CVAR

static cvarTable_t gameCvarTable[] = {

	// noset vars
	{ NULL, "gamename", GAMEVERSION , CVAR_SERVERINFO | CVAR_ROM, 0, qfalse  },
	{ NULL, "gamedate", __DATE__ , CVAR_ROM, 0, qfalse  },

#define G_CVAR_LIST
	#include "g_cvar.h"
#undef G_CVAR_LIST

};


static void G_InitGame( int levelTime, int randomSeed, int restart );
static void G_RunFrame( int levelTime );
static void G_ShutdownGame( int restart );
static void CheckExitRules( void );
static void SendScoreboardMessageToAllClients( void );

// extension interface
#ifdef Q3_VM
qboolean (*trap_GetValue)( char *value, int valueSize, const char *key );
#else
int dll_com_trapGetValue;
#endif

int	svf_self_portal2;

/*
================
vmMain

This is the only way control passes into the module.
This must be the very first function compiled into the .q3vm file
================
*/
DLLEXPORT intptr_t vmMain( int command, int arg0, int arg1, int arg2 ) {
	switch ( command ) {
	case GAME_INIT:
		G_InitGame( arg0, arg1, arg2 );
		return 0;
	case GAME_SHUTDOWN:
		G_ShutdownGame( arg0 );
		return 0;
	case GAME_CLIENT_CONNECT:
		return (intptr_t)ClientConnect( arg0, arg1, arg2 );
	case GAME_CLIENT_THINK:
		ClientThink( arg0 );
		return 0;
	case GAME_CLIENT_USERINFO_CHANGED:
		ClientUserinfoChanged( arg0 );
		return 0;
	case GAME_CLIENT_DISCONNECT:
		ClientDisconnect( arg0 );
		return 0;
	case GAME_CLIENT_BEGIN:
		ClientBegin( arg0 );
		return 0;
	case GAME_CLIENT_COMMAND:
		ClientCommand( arg0 );
		return 0;
	case GAME_RUN_FRAME:
		G_RunFrame( arg0 );
		return 0;
	case GAME_CONSOLE_COMMAND:
		return ConsoleCommand();
	case BOTAI_START_FRAME:
		return BotAIStartFrame( arg0 );
	case GAME_SERVER_STARTED:
		G_LogPrintf( "ServerStartup:\n" );
		return 0;
	case GAME_SERVER_STOPPING:
		G_LogPrintf( "ServerShutdown:\n" );
		return 0;
	}

	return -1;
}


void QDECL G_Printf( const char *fmt, ... ) {
	va_list		argptr;
	char		text[BIG_INFO_STRING];
	int			len;

	va_start( argptr, fmt );
	len = Q_vsprintf( text, fmt, argptr );
	va_end( argptr );

	text[4095] = '\0'; // truncate to 1.32b/c max print buffer size

	trap_Print( text );
}


void G_BroadcastServerCommand( int ignoreClient, const char *command ) {
	int i;
	for ( i = 0; i < level.maxclients; i++ ) {
		if ( i == ignoreClient )
			continue;
		if ( level.clients[ i ].pers.connected == CON_CONNECTED ) {
			trap_SendServerCommand( i, command );
		}
	}
}


void QDECL G_Error( const char *fmt, ... ) {
	va_list		argptr;
	char		text[1024];

	va_start( argptr, fmt );
	Q_vsprintf( text, fmt, argptr );
	va_end( argptr );

	trap_Error( text );
}


/*
================
G_FindTeams

Chain together all entities with a matching team field.
Entity teams are used for item groups and multi-entity mover groups.

All but the first will have the FL_TEAMSLAVE flag set and teammaster field set
All but the last will have the teamchain field set to the next one
================
*/
void G_FindTeams( void ) {
	gentity_t	*e, *e2;
	int		i, j;
	int		c, c2;

	c = 0;
	c2 = 0;
	for ( i=MAX_CLIENTS, e=g_entities+i ; i < level.num_entities ; i++,e++ ){
		if (!e->inuse)
			continue;
		if (!e->team)
			continue;
		if (e->flags & FL_TEAMSLAVE)
			continue;
		e->teammaster = e;
		c++;
		c2++;
		for (j=i+1, e2=e+1 ; j < level.num_entities ; j++,e2++)
		{
			if (!e2->inuse)
				continue;
			if (!e2->team)
				continue;
			if (e2->flags & FL_TEAMSLAVE)
				continue;
			if (!strcmp(e->team, e2->team))
			{
				c2++;
				e2->teamchain = e->teamchain;
				e->teamchain = e2;
				e2->teammaster = e;
				e2->flags |= FL_TEAMSLAVE;

				// make sure that targets only point at the master
				if ( e2->targetname ) {
					e->targetname = e2->targetname;
					e2->targetname = NULL;
				}
			}
		}
	}

	G_Printf ("%i teams with %i entities\n", c, c2);
}


void G_RemapTeamShaders( void ) {
#ifdef MISSIONPACK
	char string[1024];
	float f = level.time * 0.001;
	// Always emit a remap so the renderer's shader state is fully
	// determined by the current g_redteam/g_blueteam values: never
	// inherited from a prior team setting. For real clan names
	// (Stroggs/Pagans/...) we point textures/ctf2/redteam01 at
	// team_icon/<clan>_red. For color-word teams ("Red"/"Blue") the
	// derived shader name (team_icon/Red_red) has no artwork, so we
	// remap-to-self instead: the engine treats sh == sh2 as "clear the
	// remap" (see RE_RemapShader, tr_shader.c), which lets our own
	// trinity_teamicons.shader fallback take effect without spamming
	// "new shader not found" warnings or requiring a vid_restart to
	// purge a stale clan remap.
	if ( Q_stricmp( g_redteam.string, "red" ) != 0 &&
	     Q_stricmp( g_redteam.string, "blue" ) != 0 ) {
		Com_sprintf( string, sizeof(string), "team_icon/%s_red", g_redteam.string );
	} else {
		Q_strncpyz( string, "textures/ctf2/redteam01", sizeof(string) );
	}
	AddRemap("textures/ctf2/redteam01", string, f);
	AddRemap("textures/ctf2/redteam02", string, f);

	if ( Q_stricmp( g_blueteam.string, "red" ) != 0 &&
	     Q_stricmp( g_blueteam.string, "blue" ) != 0 ) {
		Com_sprintf( string, sizeof(string), "team_icon/%s_blue", g_blueteam.string );
	} else {
		Q_strncpyz( string, "textures/ctf2/blueteam01", sizeof(string) );
	}
	AddRemap("textures/ctf2/blueteam01", string, f);
	AddRemap("textures/ctf2/blueteam02", string, f);

	trap_SetConfigstring(CS_SHADERSTATE, BuildShaderStateConfig());
#endif
}


/*
=================
G_RegisterCvars
=================
*/
void G_RegisterCvars( void ) {
	qboolean remapped = qfalse;
	cvarTable_t *cv;
	int i;

	for ( i = 0, cv = gameCvarTable ; i < ARRAY_LEN( gameCvarTable ) ; i++, cv++ ) {
		trap_Cvar_Register( cv->vmCvar, cv->cvarName,
			cv->defaultString, cv->cvarFlags );
		if ( cv->vmCvar )
			cv->modificationCount = cv->vmCvar->modificationCount;

		if (cv->teamShader) {
			remapped = qtrue;
		}
	}

	if (remapped) {
		G_RemapTeamShaders();
	}

	// check some things
	if ( g_gametype.integer < 0 || g_gametype.integer >= GT_MAX_GAME_TYPE ) {
		G_Printf( "g_gametype %i is out of range, defaulting to 0\n", g_gametype.integer );
		trap_Cvar_Set( "g_gametype", "0" );
		trap_Cvar_Update( &g_gametype );
	}

	level.warmupModificationCount = g_warmup.modificationCount;

	// force g_doWarmup to 1
	trap_Cvar_Register( NULL, "g_doWarmup", "1", CVAR_ROM );
	trap_Cvar_Set( "g_doWarmup", "1" );

	// Register stats cvars (exposed via getstatus for external tools).
	trap_Cvar_Register( NULL, "g_matchState", "waiting", CVAR_SERVERINFO );
	trap_Cvar_Register( NULL, "g_warmupEndTime", "0", CVAR_SERVERINFO );
	trap_Cvar_Register( NULL, "g_levelStartTime", "0", CVAR_SERVERINFO );
	trap_Cvar_Register( NULL, "g_levelTime", "0", CVAR_SERVERINFO );
	// g_objStatus: per-gametype objective state. Outer grammar is
	// "TEAM|PLAYERS" where the pipe and PLAYERS tail are omitted when
	// empty. TEAM format depends on g_gametype; PLAYERS is always a
	// comma-separated list of "<clientNum>:<count>" entries with team
	// attribution implied by each player's team in the status player list.
	//
	//   CTF       "<red_state>:<red_carrier>,<blue_state>:<blue_carrier>"
	//             (no PLAYERS tail: carrier already in TEAM section)
	//   1FCTF     "<state>:<carrier>"  (single neutral flag, no tail)
	//   Overload  "<red_hp>,<blue_hp>[|<cn>:<destroys>,...]"
	//   Harvester "<red_skulls>,<blue_skulls>[|<cn>:<skulls_held>,...]"
	//   FFA/TDM/1v1  ""  (empty: not applicable)
	//
	// state codes (flag): 0 at base, 1 taken, 2 dropped.
	// carrier: clientNum 0-63 or -1 when not held.
	// hp: raw obelisk health, 0..g_obeliskHealth (default 2500).
	// skulls (team section): count of enemy skulls carried by team.
	// PLAYERS entries emitted only for non-zero counts.
	trap_Cvar_Register( NULL, "g_objStatus", "", CVAR_SERVERINFO );
	trap_Cvar_Register( NULL, "g_redscore", "0", CVAR_SERVERINFO );
	trap_Cvar_Register( NULL, "g_bluescore", "0", CVAR_SERVERINFO );
}


/*
=================
G_UpdateCvars
=================
*/
static void G_UpdateCvars( void ) {
	int			i;
	cvarTable_t	*cv;
	qboolean remapped = qfalse;
	qboolean recolored = qfalse;

	for ( i = 0, cv = gameCvarTable ; i < ARRAY_LEN( gameCvarTable ) ; i++, cv++ ) {
		if ( cv->vmCvar ) {
			trap_Cvar_Update( cv->vmCvar );

			if ( cv->modificationCount != cv->vmCvar->modificationCount ) {
				cv->modificationCount = cv->vmCvar->modificationCount;

				if ( cv->trackChange ) {
					G_BroadcastServerCommand( -1, va("print \"Server: %s changed to %s\n\"",
						cv->cvarName, cv->vmCvar->string ) );
					G_LogPrintf( "CvarChange: %s\\%s\n", cv->cvarName, cv->vmCvar->string );
				}

				if (cv->teamShader) {
					remapped = qtrue;
				}

				if ( cv->vmCvar == &g_forceTeamColors ) {
					recolored = qtrue;
				}
			}
		}
	}

	if (remapped) {
		G_RemapTeamShaders();
	}

	if ( recolored ) {
		for ( i = 0; i < level.maxclients; i++ ) {
			if ( level.clients[i].pers.connected != CON_DISCONNECTED ) {
				ClientUserinfoChanged( i );
			}
		}
	}
}


static void G_LocateSpawnSpots( void )
{
	gentity_t			*ent;
	vec3_t				spawn_ground;
	trace_t				tr;
	int i, n;

	level.spawnSpots[ SPAWN_SPOT_INTERMISSION ] = NULL;

	// locate all spawn spots
	n = 0;
	ent = g_entities + MAX_CLIENTS;
	for ( i = MAX_CLIENTS; i < MAX_GENTITIES; i++, ent++ ) {
		
		if ( !ent->inuse || !ent->classname )
			continue;

		// intermission/ffa spots
		if ( !Q_stricmpn( ent->classname, "info_player_", 12 ) ) {
			if ( !Q_stricmp( ent->classname+12, "intermission" ) ) {
				if ( level.spawnSpots[ SPAWN_SPOT_INTERMISSION ] == NULL ) {
					level.spawnSpots[ SPAWN_SPOT_INTERMISSION ] = ent; // put in the last slot
					ent->fteam = TEAM_FREE;
				}
				continue;
			}
			if ( !Q_stricmp( ent->classname+12, "deathmatch" ) ) {
				level.spawnSpots[n] = ent; n++;
				level.numSpawnSpotsFFA++;
				ent->fteam = TEAM_FREE;
				ent->count = 1;
				continue;
			}
			continue;
		}

		// team spawn spots
		if ( !Q_stricmpn( ent->classname, "team_CTF_", 9 ) ) {
			if ( !Q_stricmp( ent->classname+9, "redspawn" ) ) {
				level.spawnSpots[n] = ent; n++;
				level.numSpawnSpotsTeam++;
				ent->fteam = TEAM_RED;
				ent->count = 1; // means its not initial spawn point
				continue;
			}
			if ( !Q_stricmp( ent->classname+9, "bluespawn" ) ) {
				level.spawnSpots[n] = ent; n++;
				level.numSpawnSpotsTeam++;
				ent->fteam = TEAM_BLUE;
				ent->count = 1;
				continue;
			}
			// base spawn spots
			if ( !Q_stricmp( ent->classname+9, "redplayer" ) ) {
				level.spawnSpots[n] = ent; n++;
				level.numSpawnSpotsTeam++;
				ent->fteam = TEAM_RED;
				ent->count = 0;
				continue;
			}
			if ( !Q_stricmp( ent->classname+9, "blueplayer" ) ) {
				level.spawnSpots[n] = ent; n++;
				level.numSpawnSpotsTeam++;
				ent->fteam = TEAM_BLUE;
				ent->count = 0;
				continue;
			}
		}
	}
	level.numSpawnSpots = n;

	// try to lower spawn spots onto the floor to minimize nasty bouncing and to
	// give prediction a resting position instead of a fall
	for ( i = 0; i < level.numSpawnSpots; i++ ) {
		ent = level.spawnSpots[i];

		// start from where stock spawned players, which is known safe and keeps a
		// coplanar box from reading as startsolid
		ent->s.origin[2] += 9.0f;

		if ( ( trap_PointContents( ent->s.origin, ent->s.number )
			& ~( CONTENTS_FOG | CONTENTS_TRANSLUCENT ) ) != 0 ) {
			continue;	// suspect spot, keep the stock lift
		}

		VectorCopy( ent->s.origin, spawn_ground );
		spawn_ground[2] -= 41.0f;
		trap_Trace( &tr, ent->s.origin, playerMins, playerMaxs, spawn_ground,
			ent->s.number, CONTENTS_SOLID | CONTENTS_PLAYERCLIP );
		if ( !tr.startsolid && tr.fraction != 1.0f && tr.entityNum == ENTITYNUM_WORLD ) {
			ent->s.origin[2] = ceil( tr.endpos[2] );
		}
		// every other path keeps the stock lift
	}
}


/*
==================
xorshift128 PRNG - period 2^128-1
==================
*/
typedef struct { unsigned int s[4]; } xorshift128_state;

static unsigned int xorshift128( xorshift128_state *state ) {
	unsigned int t = state->s[3];
	unsigned int s = state->s[0];
	state->s[3] = state->s[2];
	state->s[2] = state->s[1];
	state->s[1] = s;
	t ^= t << 11;
	t ^= t >> 8;
	state->s[0] = t ^ s ^ (s >> 19);
	return state->s[0];
}

/*
==================
mix32 - MurmurHash3 finalizer - mixes entropy
==================
*/
static unsigned int mix32( unsigned int h ) {
	h ^= h >> 16;
	h *= 0x85ebca6b;
	h ^= h >> 13;
	h *= 0xc2b2ae35;
	h ^= h >> 16;
	return h;
}

/*
==================
G_GenerateMatchUUID

Generate a UUID v4 (random) for match identification.
Format: xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx
Uses xorshift128 PRNG with mixed entropy sources for high-quality randomness.
==================
*/
static void G_GenerateMatchUUID( char *out, int size ) {
	static const char hex[] = "0123456789abcdef";
	static unsigned int counter = 0;
	xorshift128_state rng;
	int i;
	int port;
	unsigned int rand_val;
	qtime_t now;
	int msec;

	if ( size < 37 ) {
		out[0] = '\0';
		return;
	}

	trap_RealTime( &now );
	port = trap_Cvar_VariableIntegerValue( "net_port" );
	msec = trap_Milliseconds();

	// Initialize 128-bit PRNG state with mixed entropy
	rng.s[0] = mix32( (unsigned int)(now.tm_sec + now.tm_min * 60 + now.tm_hour * 3600) ^ (msec * 2654435761u) );
	rng.s[1] = mix32( (unsigned int)(now.tm_yday + now.tm_year * 366) ^ (port * 65537u) ^ (++counter) );
	rng.s[2] = mix32( (unsigned int)(size_t)&rng ^ (unsigned int)(size_t)&now ^ msec );
	rng.s[3] = mix32( (unsigned int)(now.tm_mon + now.tm_mday * 12) ^ (counter * 2654435761u) ^ (unsigned int)(size_t)out );

	// Ensure no zero state (xorshift requirement)
	if ( rng.s[0] == 0 ) rng.s[0] = 0x12345678;
	if ( rng.s[1] == 0 ) rng.s[1] = 0x9abcdef0;
	if ( rng.s[2] == 0 ) rng.s[2] = 0xfedcba98;
	if ( rng.s[3] == 0 ) rng.s[3] = 0x76543210;

	// Warm up PRNG
	for ( i = 0; i < 16; i++ ) xorshift128( &rng );

	// Generate UUID
	for ( i = 0; i < 36; i++ ) {
		if ( i == 8 || i == 13 || i == 18 || i == 23 ) {
			out[i] = '-';
		} else if ( i == 14 ) {
			out[i] = '4';  // UUID version 4
		} else if ( i == 19 ) {
			rand_val = xorshift128( &rng );
			out[i] = hex[(rand_val & 0x3) | 0x8];  // variant bits
		} else {
			rand_val = xorshift128( &rng );
			out[i] = hex[rand_val & 0xf];
		}
	}
	out[36] = '\0';
}


/*
============
G_InitGame

============
*/
static void G_InitGame( int levelTime, int randomSeed, int restart ) {
	char value[ MAX_CVAR_VALUE_STRING ];
	int	i;

	G_Printf ("------- Game Initialization -------\n");
	G_Printf ("gamename: %s\n", GAMEVERSION);
	G_Printf ("gamedate: %s\n", __DATE__);

	G_VR_Init();

	// extension interface
	trap_Cvar_VariableStringBuffer( "//trap_GetValue", value, sizeof( value ) );
	if ( value[0] ) {
#ifdef Q3_VM
		trap_GetValue = (void*)~atoi( value );
#else
		dll_com_trapGetValue = atoi( value );
#endif
		if ( trap_GetValue( value, sizeof( value ), "SVF_SELF_PORTAL2_Q3E" ) ) {
			svf_self_portal2 = atoi( value );
		} else {
			svf_self_portal2 = 0;
		}
	}

	srand( randomSeed );

	G_RegisterCvars();

	// Signal to engine that this game supports server lifecycle events
	trap_Cvar_Set( "g_serverEvents", "1" );

	G_ProcessIPBans();

	G_InitMemory();

	// set some level globals
	memset( &level, 0, sizeof( level ) );
	level.time = levelTime;

	level.startTime = levelTime;

	level.previousTime = levelTime;
	level.msec = FRAMETIME;

	// Seed warmup state before the cvar sync below: the zeroed struct
	// reads as "match live", and SP_worldspawn's identical init runs
	// too late: the stale "active" made the TV auto-recorder open on
	// empty arenas.
	if ( g_gametype.integer != GT_SINGLE_PLAYER ) {
		level.warmupTime = -1;
	}

	// Sync match-state cvars to the freshly-init'd level so the
	// InitGame log line's serverinfo embed and any UDP status poll
	// between now and WarmupEnd see this map's values.
	G_UpdateMatchStateCvars();

	level.snd_fry = G_SoundIndex("sound/player/fry.wav");	// FIXME standing in lava / slime
	G_TrinityAnnounceInit();

	// Generate unique match identifier and expose to engine
	G_GenerateMatchUUID( level.matchUUID, sizeof( level.matchUUID ) );
	trap_Cvar_Set( "g_matchUUID", level.matchUUID );

	if ( g_gametype.integer != GT_SINGLE_PLAYER && g_log.string[0] ) {
		if ( g_logSync.integer ) {
			trap_FS_FOpenFile( g_log.string, &level.logFile, FS_APPEND_SYNC );
		} else {
			trap_FS_FOpenFile( g_log.string, &level.logFile, FS_APPEND );
		}
		if ( level.logFile == FS_INVALID_HANDLE ) {
			G_Printf( "WARNING: Couldn't open logfile: %s\n", g_log.string );
		} else {
			char	serverinfo[MAX_INFO_STRING];

			trap_GetServerinfo( serverinfo, sizeof( serverinfo ) );

			G_LogPrintf("------------------------------------------------------------\n" );
			G_LogPrintf("InitGame: \\g_matchUUID\\%s%s\n", level.matchUUID, serverinfo );
		}
	} else {
		G_Printf( "Not logging to disk.\n" );
	}

	G_InitWorldSession();

	// initialize all entities for this game
	memset( g_entities, 0, MAX_GENTITIES * sizeof(g_entities[0]) );
	level.gentities = g_entities;

	// initialize all clients for this game
	level.maxclients = g_maxclients.integer;
	memset( g_clients, 0, MAX_CLIENTS * sizeof(g_clients[0]) );
	level.clients = g_clients;

	// set client fields on player ents
	for ( i=0 ; i<level.maxclients ; i++ ) {
		g_entities[i].client = level.clients + i;
	}

	// always leave room for the max number of clients,
	// even if they aren't all used, so numbers inside that
	// range are NEVER anything but clients
	level.num_entities = MAX_CLIENTS;

	for ( i = 0 ; i < MAX_CLIENTS ; i++ ) {
		g_entities[ i ].classname = "clientslot";
	}

	// let the server system know where the entites are
	trap_LocateGameData( level.gentities, level.num_entities, sizeof( gentity_t ), 
		&level.clients[0].ps, sizeof( level.clients[0] ) );

	// reserve some spots for dead player bodies
	InitBodyQue();

	ClearRegisteredItems();

	// parse the key/value pairs and spawn gentities
	G_SpawnEntitiesFromString();

	// general initialization
	G_FindTeams();

	// make sure we have flags for CTF, etc
	if( g_gametype.integer >= GT_TEAM ) {
		G_CheckTeamItems();
	}

	SaveRegisteredItems();

	G_LocateSpawnSpots();

	G_Printf ("-----------------------------------\n");

	if( g_gametype.integer == GT_SINGLE_PLAYER || trap_Cvar_VariableIntegerValue( "com_buildScript" ) ) {
		G_ModelIndex( SP_PODIUM_MODEL );
	}

#ifdef MISSIONPACK
	G_InitClans();
	level.singlePlayer = ( g_singlePlayer.integer != 0 );
#endif

	if ( trap_Cvar_VariableIntegerValue( "bot_enable" ) ) {
		BotAISetup( restart );
		BotAILoadMap( restart );
		G_InitBots( restart );
	}

	G_RemapTeamShaders();

	// don't forget to reset times
	trap_SetConfigstring( CS_INTERMISSION, "" );

	if ( g_gametype.integer != GT_SINGLE_PLAYER ) {
		// launch rotation system on first map load
		if ( trap_Cvar_VariableIntegerValue( SV_ROTATION ) == 0 ) {
			trap_Cvar_Set( SV_ROTATION, "1" );
			level.denyMapRestart = qtrue;
			ParseMapRotation();
			// only guards the parse above; left set, it turns the first
			// map's ExitLevel fallback (G_LoadMap(NULL)) into a no-op and
			// wedges the level at intermission
			level.denyMapRestart = qfalse;
		}
	}
}


/*
=================
G_ShutdownGame
=================
*/
static void G_ShutdownGame( int restart )
{
	// Emit exit event if not already logged for this match
	if ( !level.exitLogged ) {
		LogExit( "Server shutdown." );
	}

	G_Printf ("==== ShutdownGame ====\n");

	if ( level.logFile != FS_INVALID_HANDLE ) {
		G_LogPrintf("ShutdownGame: \\g_matchUUID\\%s\n", level.matchUUID );
		G_LogPrintf("------------------------------------------------------------\n" );
		trap_FS_FCloseFile( level.logFile );
		level.logFile = FS_INVALID_HANDLE;
	}

	// write all the client session data so we can get it back
	G_WriteSessionData();

	if ( trap_Cvar_VariableIntegerValue( "bot_enable" ) ) {
		BotAIShutdown( restart );
	}
}



//===================================================================

#ifndef GAME_HARD_LINKED
// this is only here so the functions in q_shared.c and bg_*.c can link

void QDECL Com_Error( int level, const char *fmt, ... ) {
	va_list		argptr;
	char		text[4096];

	va_start( argptr, fmt );
	Q_vsprintf( text, fmt, argptr );
	va_end( argptr );

	trap_Error( text );
}


void QDECL Com_Printf( const char *fmt, ... ) {
	va_list		argptr;
	char		text[4096];

	va_start( argptr, fmt );
	Q_vsprintf( text, fmt, argptr );
	va_end( argptr );

	trap_Print( text );
}

#endif

/*
========================================================================

PLAYER COUNTING / SCORE SORTING

========================================================================
*/

/*
=============
AddTournamentPlayer

If there are less than two tournament players, put a
spectator in the game and restart
=============
*/
void AddTournamentPlayer( void ) {
	int			i;
	gclient_t	*client;
	gclient_t	*nextInLine;

	if ( level.numPlayingClients >= 2 ) {
		return;
	}

	// never change during intermission
	if ( level.intermissiontime ) {
		return;
	}

	nextInLine = NULL;

	for ( i = 0 ; i < level.maxclients ; i++ ) {
		client = &level.clients[i];
		if ( client->pers.connected != CON_CONNECTED ) {
			continue;
		}
		if ( client->sess.sessionTeam != TEAM_SPECTATOR ) {
			continue;
		}
		// never select the dedicated follow or scoreboard clients
		if ( client->sess.spectatorState == SPECTATOR_SCOREBOARD || 
			client->sess.spectatorClient < 0  ) {
			continue;
		}

		if ( !nextInLine || client->sess.spectatorTime > nextInLine->sess.spectatorTime ) {
			nextInLine = client;
		}
	}

	if ( !nextInLine ) {
		return;
	}

	level.warmupTime = -1;

	// set them to free-for-all team
	SetTeam( &g_entities[ nextInLine - level.clients ], "f" );
}


/*
=======================
RemoveTournamentLoser

Make the loser a spectator at the back of the line
=======================
*/
void RemoveTournamentLoser( void ) {
	int			clientNum;

	if ( level.numPlayingClients != 2 ) {
		return;
	}

	clientNum = level.sortedClients[1];

	if ( level.clients[ clientNum ].pers.connected != CON_CONNECTED ) {
		return;
	}

	// make them a spectator
	SetTeam( &g_entities[ clientNum ], "s" );
}


/*
=======================
RemoveTournamentWinner
=======================
*/
void RemoveTournamentWinner( void ) {
	int			clientNum;

	if ( level.numPlayingClients != 2 ) {
		return;
	}

	clientNum = level.sortedClients[0];

	if ( level.clients[ clientNum ].pers.connected != CON_CONNECTED ) {
		return;
	}

	// make them a spectator
	SetTeam( &g_entities[ clientNum ], "s" );
}


/*
=======================
AdjustTournamentScores
=======================
*/
void AdjustTournamentScores( void ) {
	int			clientNum;

	clientNum = level.sortedClients[0];
	if ( level.clients[ clientNum ].pers.connected == CON_CONNECTED ) {
		level.clients[ clientNum ].sess.wins++;
		ClientUserinfoChanged( clientNum );
	}

	clientNum = level.sortedClients[1];
	if ( level.clients[ clientNum ].pers.connected == CON_CONNECTED ) {
		level.clients[ clientNum ].sess.losses++;
		ClientUserinfoChanged( clientNum );
	}

}


/*
=============
SortRanks
=============
*/
static int QDECL SortRanks( const void *a, const void *b ) {
	gclient_t	*ca, *cb;

	ca = &level.clients[*(int *)a];
	cb = &level.clients[*(int *)b];

	// sort special clients last
	if ( ca->sess.spectatorState == SPECTATOR_SCOREBOARD || ca->sess.spectatorClient < 0 ) {
		return 1;
	}
	if ( cb->sess.spectatorState == SPECTATOR_SCOREBOARD || cb->sess.spectatorClient < 0  ) {
		return -1;
	}

	// then connecting clients
	if ( ca->pers.connected == CON_CONNECTING ) {
		return 1;
	}
	if ( cb->pers.connected == CON_CONNECTING ) {
		return -1;
	}

	// then spectators
	if ( ca->sess.sessionTeam == TEAM_SPECTATOR && cb->sess.sessionTeam == TEAM_SPECTATOR ) {
		if ( ca->sess.spectatorTime > cb->sess.spectatorTime ) {
			return -1;
		}
		if ( ca->sess.spectatorTime < cb->sess.spectatorTime ) {
			return 1;
		}
		return 0;
	}
	if ( ca->sess.sessionTeam == TEAM_SPECTATOR ) {
		return 1;
	}
	if ( cb->sess.sessionTeam == TEAM_SPECTATOR ) {
		return -1;
	}

	// then sort by score
	if ( ca->ps.persistant[PERS_SCORE]
		> cb->ps.persistant[PERS_SCORE] ) {
		return -1;
	}
	if ( ca->ps.persistant[PERS_SCORE]
		< cb->ps.persistant[PERS_SCORE] ) {
		return 1;
	}
	return 0;
}


/*
============
CalculateRanks

Recalculates the score ranks of all players
This will be called on every client connect, begin, disconnect, death,
and team change.
============
*/
void CalculateRanks( void ) {
	int		i;
	int		rank;
	int		score;
	int		newScore;
	gclient_t	*cl;

	if ( level.restarted )
		return;

	level.follow1 = -1;
	level.follow2 = -1;
	level.numConnectedClients = 0;
	level.numNonSpectatorClients = 0;
	level.numPlayingClients = 0;
	level.numVotingClients = 0;		// don't count bots
	for (i = 0; i < ARRAY_LEN(level.numteamVotingClients); i++) {
		level.numteamVotingClients[i] = 0;
	}
	for ( i = 0 ; i < level.maxclients ; i++ ) {
		if ( level.clients[i].pers.connected != CON_DISCONNECTED ) {
			level.sortedClients[level.numConnectedClients] = i;
			level.numConnectedClients++;

			if ( level.clients[i].sess.sessionTeam != TEAM_SPECTATOR ) {
				level.numNonSpectatorClients++;
			
				// decide if this should be auto-followed
				if ( level.clients[i].pers.connected == CON_CONNECTED ) {
					level.numPlayingClients++;
					if ( !(g_entities[i].r.svFlags & SVF_BOT) ) {
						level.numVotingClients++;
						if ( level.clients[i].sess.sessionTeam == TEAM_RED )
							level.numteamVotingClients[0]++;
						else if ( level.clients[i].sess.sessionTeam == TEAM_BLUE )
							level.numteamVotingClients[1]++;
					}
					if ( level.follow1 == -1 ) {
						level.follow1 = i;
					} else if ( level.follow2 == -1 ) {
						level.follow2 = i;
					}
				}
			}
		}
	}

	qsort( level.sortedClients, level.numConnectedClients, 
		sizeof(level.sortedClients[0]), SortRanks );

	// set the rank value for all clients that are connected and not spectators
	if ( g_gametype.integer >= GT_TEAM ) {
		// in team games, rank is just the order of the teams, 0=red, 1=blue, 2=tied
		for ( i = 0;  i < level.numConnectedClients; i++ ) {
			cl = &level.clients[ level.sortedClients[i] ];
			if ( level.teamScores[TEAM_RED] == level.teamScores[TEAM_BLUE] ) {
				cl->ps.persistant[PERS_RANK] = 2;
			} else if ( level.teamScores[TEAM_RED] > level.teamScores[TEAM_BLUE] ) {
				cl->ps.persistant[PERS_RANK] = 0;
			} else {
				cl->ps.persistant[PERS_RANK] = 1;
			}
		}
	} else {	
		rank = -1;
		score = MAX_QINT;
		for ( i = 0;  i < level.numPlayingClients; i++ ) {
			cl = &level.clients[ level.sortedClients[i] ];
			newScore = cl->ps.persistant[PERS_SCORE];
			if ( i == 0 || newScore != score ) {
				rank = i;
				// assume we aren't tied until the next client is checked
				level.clients[ level.sortedClients[i] ].ps.persistant[PERS_RANK] = rank;
			} else {
				// we are tied with the previous client
				level.clients[ level.sortedClients[i-1] ].ps.persistant[PERS_RANK] = rank | RANK_TIED_FLAG;
				level.clients[ level.sortedClients[i] ].ps.persistant[PERS_RANK] = rank | RANK_TIED_FLAG;
			}
			score = newScore;
			if ( g_gametype.integer == GT_SINGLE_PLAYER && level.numPlayingClients == 1 ) {
				level.clients[ level.sortedClients[i] ].ps.persistant[PERS_RANK] = rank | RANK_TIED_FLAG;
			}
		}
	}

	// set the CS_SCORES1/2 configstrings, which will be visible to everyone
	if ( g_gametype.integer >= GT_TEAM ) {
		trap_SetConfigstring( CS_SCORES1, va("%i", level.teamScores[TEAM_RED] ) );
		trap_SetConfigstring( CS_SCORES2, va("%i", level.teamScores[TEAM_BLUE] ) );
		trap_Cvar_Set( "g_redscore", va("%i", level.teamScores[TEAM_RED]) );
		trap_Cvar_Set( "g_bluescore", va("%i", level.teamScores[TEAM_BLUE]) );
	} else {
		if ( level.numConnectedClients == 0 ) {
			trap_SetConfigstring( CS_SCORES1, va("%i", SCORE_NOT_PRESENT) );
			trap_SetConfigstring( CS_SCORES2, va("%i", SCORE_NOT_PRESENT) );
		} else if ( level.numConnectedClients == 1 ) {
			trap_SetConfigstring( CS_SCORES1, va("%i", level.clients[ level.sortedClients[0] ].ps.persistant[PERS_SCORE] ) );
			trap_SetConfigstring( CS_SCORES2, va("%i", SCORE_NOT_PRESENT) );
		} else {
			trap_SetConfigstring( CS_SCORES1, va("%i", level.clients[ level.sortedClients[0] ].ps.persistant[PERS_SCORE] ) );
			trap_SetConfigstring( CS_SCORES2, va("%i", level.clients[ level.sortedClients[1] ].ps.persistant[PERS_SCORE] ) );
		}
	}

	// see if it is time to end the level
	CheckExitRules();

	// if we are at the intermission, send the new info to everyone
	if ( level.intermissiontime ) {
		SendScoreboardMessageToAllClients();
	}
}


/*
========================================================================

MAP CHANGING

========================================================================
*/

/*
========================
SendScoreboardMessageToAllClients

Do this at BeginIntermission time and whenever ranks are recalculated
due to enters/exits/forced team changes
========================
*/
static void SendScoreboardMessageToAllClients( void ) {
	int		i;

	for ( i = 0 ; i < level.maxclients ; i++ ) {
		if ( level.clients[ i ].pers.connected == CON_CONNECTED ) {
			DeathmatchScoreboardMessage( g_entities + i );
		}
	}
}


/*
========================
MoveClientToIntermission

When the intermission starts, this will be called for all players.
If a new client connects, this will be called after the spawn function.
========================
*/
void MoveClientToIntermission( gentity_t *ent ) {
	
	gclient_t * client;
	
	client = ent->client;
	
	// take out of follow mode if needed
	if ( client->sess.spectatorState == SPECTATOR_FOLLOW ) {
		StopFollowing( ent, qtrue );
	}

	// move to the spot
	VectorCopy( level.intermission_origin, ent->s.origin );
	VectorCopy( level.intermission_origin, client->ps.origin );
	SetClientViewAngle( ent, level.intermission_angle );
	client->ps.pm_type = PM_INTERMISSION;

	// clean up powerup info
	memset( client->ps.powerups, 0, sizeof( client->ps.powerups ) );

	client->ps.eFlags = ( client->ps.eFlags & ~EF_PERSISTANT ) | ( client->ps.eFlags & EF_PERSISTANT );

	ent->s.eFlags = client->ps.eFlags;
	ent->s.eType = ET_GENERAL;
	ent->s.modelindex = 0;
	ent->s.loopSound = 0;
	ent->s.event = 0;
	ent->r.contents = 0;

	ent->s.legsAnim = LEGS_IDLE;
	ent->s.torsoAnim = TORSO_STAND;
}


/*
==================
FindIntermissionPoint

This is also used for spectator spawns
==================
*/
void FindIntermissionPoint( void ) {
	gentity_t	*ent, *target;
	vec3_t		dir;

	if ( level.intermission_spot ) // search only once
		return;

	// find the intermission spot
	ent = level.spawnSpots[ SPAWN_SPOT_INTERMISSION ];

	if ( !ent ) { // the map creator forgot to put in an intermission point...
		SelectSpawnPoint( NULL, vec3_origin, level.intermission_origin, level.intermission_angle );
	} else {
		VectorCopy (ent->s.origin, level.intermission_origin);
		VectorCopy (ent->s.angles, level.intermission_angle);
		// if it has a target, look towards it
		if ( ent->target ) {
			target = G_PickTarget( ent->target );
			if ( target ) {
				VectorSubtract( target->s.origin, level.intermission_origin, dir );
				vectoangles( dir, level.intermission_angle );
			}
		}
	}

	level.intermission_spot = qtrue;
}


/*
==================
BeginIntermission
==================
*/
void BeginIntermission( void ) {
	int			i;
	gentity_t	*client;

	if ( level.intermissiontime ) {
		return;	// already active
	}

	// if in tournement mode, change the wins / losses
	if ( g_gametype.integer == GT_TOURNAMENT ) {
		AdjustTournamentScores();
	}

	level.intermissiontime = level.time;
	G_LogPrintf( "MatchState: intermission\n" );
	G_UpdateMatchStateCvars();
	FindIntermissionPoint();

	// move all clients to the intermission point
	for ( i = 0 ; i < level.maxclients ; i++ ) {
		client = g_entities + i;
		if ( !client->inuse )
			continue;

		// respawn if dead
		if ( client->health <= 0 ) {
			respawn( client );
		}

		if ( client->client->hook ) {
			Weapon_HookFree( client->client->hook );
		}

		MoveClientToIntermission( client );
	}

#ifdef MISSIONPACK
	if (g_singlePlayer.integer) {
		trap_Cvar_Set("ui_singlePlayerActive", "0");
		UpdateTournamentInfo();
	}
#else
	// if single player game
	if ( g_gametype.integer == GT_SINGLE_PLAYER ) {
		UpdateTournamentInfo();
		SpawnModelsOnVictoryPads();
	}
#endif

	// send the current scoring to all clients
	SendScoreboardMessageToAllClients();
}


/*
=============
ExitLevel

When the intermission has been exited, the server is either killed
or moved to a new level based on the "nextmap" cvar 
=============
*/
void ExitLevel( void ) {
	int		i;
	gclient_t *cl;

	//bot interbreeding
	BotInterbreedEndMatch();

	// if we are running a tournement map, kick the loser to spectator status,
	// which will automatically grab the next spectator and restart
	if ( g_gametype.integer == GT_TOURNAMENT  ) {
		if ( !level.restarted ) {
			RemoveTournamentLoser();
			trap_SendConsoleCommand( EXEC_APPEND, "map_restart 0\n" );
			level.restarted = qtrue;
			level.intermissiontime = 0;
		}
		return;	
	}

	level.intermissiontime = 0;

#ifdef MISSIONPACK
	// must run before the team scores are reset below
	G_RotateLosingClan();
#endif

	// reset all the scores so we don't enter the intermission again
	level.teamScores[TEAM_RED] = 0;
	level.teamScores[TEAM_BLUE] = 0;
	for ( i = 0 ; i < level.maxclients ; i++ ) {
		cl = level.clients + i;
		if ( cl->pers.connected != CON_CONNECTED ) {
			continue;
		}
		cl->ps.persistant[PERS_SCORE] = 0;
	}

	// we need to do this here before changing to CON_CONNECTING
	G_WriteSessionData();

	// change all client states to connecting, so the early players into the
	// next level will know the others aren't done reconnecting
	for ( i = 0 ; i < level.maxclients ; i++ ) {
		if ( level.clients[i].pers.connected == CON_CONNECTED ) {
			level.clients[i].pers.connected = CON_CONNECTING;
		}
	}

	if ( !ParseMapRotation() ) {
		char val[ MAX_CVAR_VALUE_STRING ];

		trap_Cvar_VariableStringBuffer( "nextmap", val, sizeof( val ) );

		if ( !val[0] || !Q_stricmpn( val, "map_restart ", 12 ) )
			G_LoadMap( NULL );
		else
			trap_SendConsoleCommand( EXEC_APPEND, "vstr nextmap\n" );
	} 
}


/*
=================
G_LogPrintf

Print to the logfile with a time stamp if it is open
Format: ISO 8601 local timestamp, then message
=================
*/
void QDECL G_LogPrintf( const char *fmt, ... ) {
	va_list		argptr;
	char		string[BIG_INFO_STRING];
	int			len, n, msgStart, i;
	qtime_t		now;

	// ISO 8601 timestamp (local server time)
	trap_RealTime( &now );
	len = Com_sprintf( string, sizeof( string ), "%04i-%02i-%02iT%02i:%02i:%02i ",
		now.tm_year + 1900, now.tm_mon + 1, now.tm_mday,
		now.tm_hour, now.tm_min, now.tm_sec );

	msgStart = len;

	va_start( argptr, fmt );
	Q_vsprintf( string + len, fmt, argptr );
	va_end( argptr );

	n = (int)strlen( string );

	// a line of the log is one event, ended by the format's own line break
	for ( i = msgStart; i < n - 1; i++ ) {
		if ( (byte)string[i] < ' ' ) {
			string[i] = ' ';
		}
	}

	if ( g_dedicated.integer ) {
		G_Printf( "%s", string + msgStart );
	}

	if ( level.logFile == FS_INVALID_HANDLE ) {
		return;
	}

	trap_FS_Write( string, n, level.logFile );
}


/*
================
LogExit

Append information about this game to the log file
================
*/
void LogExit( const char *string ) {
	int				i, numSorted;
	gclient_t		*cl;
#ifdef MISSIONPACK
	qboolean won = qtrue;
#endif
	// Include team scores in Exit line for team game types
	if ( g_gametype.integer >= GT_TEAM ) {
		G_LogPrintf( "Exit: %s \\g_matchUUID\\%s\\g_redScore\\%i\\g_blueScore\\%i\n",
			string, level.matchUUID,
			level.teamScores[TEAM_RED], level.teamScores[TEAM_BLUE] );
	} else {
		G_LogPrintf( "Exit: %s \\g_matchUUID\\%s\n", string, level.matchUUID );
	}

	level.exitLogged = qtrue;
	level.intermissionQueued = level.time;

	// this will keep the clients from playing any voice sounds
	// that will get cut off when the queued intermission starts
	trap_SetConfigstring( CS_INTERMISSION, "1" );

	// don't send more than 32 scores (FIXME?)
	numSorted = level.numConnectedClients;
	if ( numSorted > 32 ) {
		numSorted = 32;
	}

	for (i=0 ; i < numSorted ; i++) {
		int		ping;

		cl = &level.clients[level.sortedClients[i]];

		if ( cl->sess.sessionTeam == TEAM_SPECTATOR ) {
			continue;
		}
		if ( cl->pers.connected == CON_CONNECTING ) {
			continue;
		}

		ping = cl->ps.ping < 999 ? cl->ps.ping : 999;

		// Trailing reset: netname can end on any ^N code, and without
		// the reset the dedicated-server console (G_LogPrintf fans out
		// to G_Printf when g_dedicated) inherits that color for the
		// next line's timestamp: most visibly during the /rcon rotate
		// scoreboard dump.
		G_LogPrintf( "score: %i  ping: %i  team: %i  client: %i %s" S_COLOR_WHITE "\n", cl->ps.persistant[PERS_SCORE], ping, cl->sess.sessionTeam, level.sortedClients[i], cl->pers.netname );
#ifdef MISSIONPACK
		if (g_singlePlayer.integer && g_gametype.integer == GT_TOURNAMENT) {
			if (g_entities[cl - level.clients].r.svFlags & SVF_BOT && cl->ps.persistant[PERS_RANK] == 0) {
				won = qfalse;
			}
		}
#endif

	}

#ifdef MISSIONPACK
	if (g_singlePlayer.integer) {
		if (g_gametype.integer >= GT_CTF) {
			won = level.teamScores[TEAM_RED] > level.teamScores[TEAM_BLUE];
		}
		trap_SendConsoleCommand( EXEC_APPEND, (won) ? "spWin\n" : "spLose\n" );
	}
#endif


}


/*
=================
CheckIntermissionExit

The level will stay at the intermission for a minimum of 5 seconds
If all players wish to continue, the level will then exit.
If one or more players have not acknowledged the continue, the game will
wait 10 seconds before going on.
=================
*/
void CheckIntermissionExit( void ) {
	int			ready, notReady;
	int			i;
	gclient_t	*cl;
	int			readyMask;

	if ( g_gametype.integer == GT_SINGLE_PLAYER )
		return;

	// see which players are ready
	ready = 0;
	notReady = 0;
	readyMask = 0;
	for ( i = 0 ; i < level.maxclients ; i++) {
		cl = level.clients + i;
		if ( cl->pers.connected != CON_CONNECTED ) {
			continue;
		}

		if ( g_entities[i].r.svFlags & SVF_BOT ) {
			cl->readyToExit = qtrue;
		} 

		if ( cl->readyToExit ) {
			ready++;
			if ( i < 16 ) {
				readyMask |= 1 << i;
			}
		} else {
			notReady++;
		}
	}

	// vote in progress
	if ( level.voteTime || level.voteExecuteTime ) {
		ready  = 0;
		notReady = 1;
	}

	// copy the readyMask to each player's stats so
	// it can be displayed on the scoreboard
	for ( i = 0 ; i < level.maxclients ; i++) {
		cl = level.clients + i;
		if ( cl->pers.connected != CON_CONNECTED ) {
			continue;
		}
		cl->ps.stats[STAT_CLIENTS_READY] = readyMask;
	}

	// never exit in less than five seconds
	if ( level.time < level.intermissiontime + 5000 ) {
		return;
	}

	// if nobody wants to go, clear timer
	if ( !ready && notReady ) {
		level.readyToExit = qfalse;
		return;
	}

	// if everyone wants to go, go now
	if ( !notReady ) {
		ExitLevel();
		return;
	}

	// the first person to ready starts the ten second timeout
	if ( !level.readyToExit ) {
		level.readyToExit = qtrue;
		level.exitTime = level.time + 10000;
	}

	// if we have waited ten seconds since at least one player
	// wanted to exit, go ahead
	if ( level.time < level.exitTime ) {
		return;
	}

	ExitLevel();
}


/*
=============
ScoreIsTied
=============
*/
static qboolean ScoreIsTied( void ) {
	int		a, b;

	if ( level.numPlayingClients < 2 ) {
		return qfalse;
	}
	
	if ( g_gametype.integer >= GT_TEAM ) {
		return level.teamScores[TEAM_RED] == level.teamScores[TEAM_BLUE];
	}

	a = level.clients[level.sortedClients[0]].ps.persistant[PERS_SCORE];
	b = level.clients[level.sortedClients[1]].ps.persistant[PERS_SCORE];

	return a == b;
}


/*
=================
CheckExitRules

There will be a delay between the time the exit is qualified for
and the time everyone is moved to the intermission spot, so you
can see the last frag.
=================
*/
static void CheckExitRules( void ) {
 	int			i;
	gclient_t	*cl;

	// if at the intermission, wait for all non-bots to
	// signal ready, then go to next level
	if ( level.intermissiontime ) {
		CheckIntermissionExit();
		return;
	}

	if ( level.intermissionQueued ) {
#ifdef MISSIONPACK
		int time = (g_singlePlayer.integer) ? SP_INTERMISSION_DELAY_TIME : INTERMISSION_DELAY_TIME;
		if ( level.time - level.intermissionQueued >= time ) {
			level.intermissionQueued = 0;
			BeginIntermission();
		}
#else
		if ( level.time - level.intermissionQueued >= INTERMISSION_DELAY_TIME ) {
			level.intermissionQueued = 0;
			BeginIntermission();
		}
#endif
		return;
	}

	if ( g_timelimit.integer && !level.warmupTime ) {
		if ( level.time - level.startTime >= g_timelimit.integer*60000 ) {
			if ( ScoreIsTied() ) {
				// announce overtime once
				if ( !level.inOvertime ) {
					level.inOvertime = qtrue;
					G_BroadcastServerCommand( -1, "print \"Overtime!\n\"" );
					G_LogPrintf( "Overtime:\n" );
					G_UpdateMatchStateCvars();
				}
				// check overtime limit
				if ( g_overtimelimit.integer > 0 ) {
					int overtimeElapsed = level.time - level.startTime
										- g_timelimit.integer * 60000;
					if ( overtimeElapsed >= g_overtimelimit.integer * 60000 ) {
						G_BroadcastServerCommand( -1, "print \"Overtime limit reached.\n\"" );
						LogExit( "Overtime timelimit hit." );
						return;
					}
				}
				return;
			}
			G_BroadcastServerCommand( -1, "print \"Timelimit hit.\n\"" );
			LogExit( "Timelimit hit." );

			// On timelimit in FFA/1v1, identify the winner by highest score
			// and announce. Skipped for team games (no single-player winner).
			// No ScoreIsTied() check needed: the tied case branched into
			// overtime earlier in this function, so reaching here implies
			// a unique winner exists.
			if ( g_gametype.integer == GT_FFA || g_gametype.integer == GT_TOURNAMENT ) {
				int		j, bestScore, bestClient;
				gclient_t *winCl;
				bestScore = -999999;
				bestClient = -1;
				for ( j = 0; j < level.maxclients; j++ ) {
					winCl = level.clients + j;
					if ( winCl->pers.connected != CON_CONNECTED ) continue;
					if ( winCl->sess.sessionTeam != TEAM_FREE ) continue;
					if ( winCl->ps.persistant[PERS_SCORE] > bestScore ) {
						bestScore = winCl->ps.persistant[PERS_SCORE];
						bestClient = j;
					}
				}
				if ( bestClient >= 0 ) {
					G_TrinityAnnounceWinner( bestClient );
				}
			} else if ( g_gametype.integer >= GT_TEAM ) {
				// ScoreIsTied() above already redirected ties into overtime,
				// so a strict winner exists here.
				int winTeam = ( level.teamScores[TEAM_RED] > level.teamScores[TEAM_BLUE] )
					? TEAM_RED : TEAM_BLUE;
				G_TrinityAnnounceTeamWinner( winTeam );
			}

			return;
		}
	}

	if ( level.numPlayingClients < 2 ) {
		return;
	}

	// don't end on fraglimit/capturelimit while tied
	if ( ScoreIsTied() ) {
		return;
	}

	if ( g_gametype.integer < GT_CTF && g_fraglimit.integer ) {
		if ( level.teamScores[TEAM_RED] >= g_fraglimit.integer ) {
			G_BroadcastServerCommand( -1, "print \"Red hit the fraglimit.\n\"" );
			LogExit( "Fraglimit hit." );
			G_TrinityAnnounceTeamWinner( TEAM_RED );
			return;
		}

		if ( level.teamScores[TEAM_BLUE] >= g_fraglimit.integer ) {
			G_BroadcastServerCommand( -1, "print \"Blue hit the fraglimit.\n\"" );
			LogExit( "Fraglimit hit." );
			G_TrinityAnnounceTeamWinner( TEAM_BLUE );
			return;
		}

		for ( i = 0 ; i < level.maxclients ; i++ ) {
			cl = level.clients + i;
			if ( cl->pers.connected != CON_CONNECTED ) {
				continue;
			}
			if ( cl->sess.sessionTeam != TEAM_FREE ) {
				continue;
			}

			if ( cl->ps.persistant[PERS_SCORE] >= g_fraglimit.integer ) {
				LogExit( "Fraglimit hit." );
				G_BroadcastServerCommand( -1, va("print \"%s" S_COLOR_WHITE " hit the fraglimit.\n\"",
					cl->pers.netname ) );

				// Trinity win announcement for the winning client. No-op
				// if not verified. cl - level.clients is the winner's clientNum.
				G_TrinityAnnounceWinner( cl - level.clients );
				return;
			}
		}
	}

	if ( g_gametype.integer >= GT_CTF && g_capturelimit.integer ) {

		if ( level.teamScores[TEAM_RED] >= g_capturelimit.integer ) {
			G_BroadcastServerCommand( -1, "print \"Red hit the capturelimit.\n\"" );
			LogExit( "Capturelimit hit." );
			G_TrinityAnnounceTeamWinner( TEAM_RED );
			return;
		}

		if ( level.teamScores[TEAM_BLUE] >= g_capturelimit.integer ) {
			G_BroadcastServerCommand( -1, "print \"Blue hit the capturelimit.\n\"" );
			LogExit( "Capturelimit hit." );
			G_TrinityAnnounceTeamWinner( TEAM_BLUE );
			return;
		}
	}
}


static void ClearBodyQue( void ) {
	int	i;
	gentity_t	*ent;

	for ( i = 0 ; i < BODY_QUEUE_SIZE ; i++ ) {
		ent = level.bodyQue[ i ];
		if ( ent->r.linked || ent->physicsObject ) {
			trap_UnlinkEntity( ent );
			ent->physicsObject = qfalse;
		}
	}
}


/*
=================
G_UpdateMatchStateCvars

Update cvars that expose match state to external tools (e.g. stats collectors)
=================
*/
void G_UpdateMatchStateCvars( void ) {
	if ( level.warmupTime == -1 ) {
		trap_Cvar_Set( "g_matchState", "waiting" );
		trap_Cvar_Set( "g_warmupEndTime", "0" );
	} else if ( level.warmupTime > 0 && level.warmupTime > level.time ) {
		trap_Cvar_Set( "g_matchState", "warmup" );
		trap_Cvar_Set( "g_warmupEndTime", va( "%d", level.warmupTime ) );
	} else if ( level.intermissiontime ) {
		trap_Cvar_Set( "g_matchState", "intermission" );
		trap_Cvar_Set( "g_warmupEndTime", "0" );
	} else if ( level.inOvertime ) {
		trap_Cvar_Set( "g_matchState", "overtime" );
		trap_Cvar_Set( "g_warmupEndTime", "0" );
	} else {
		trap_Cvar_Set( "g_matchState", "active" );
		trap_Cvar_Set( "g_warmupEndTime", "0" );
	}
	trap_Cvar_Set( "g_levelStartTime", va( "%d", level.startTime ) );

	// Per-tick refresh catches carrier-disconnect edges that
	// Team_SetFlagStatus's event-driven path misses.
	if ( g_gametype.integer == GT_CTF ) {
		int redCarrier = Team_GetFlagCarrier( PW_REDFLAG );
		int blueCarrier = Team_GetFlagCarrier( PW_BLUEFLAG );
		trap_Cvar_Set( "g_objStatus", va( "%d:%d,%d:%d",
			teamgame.redStatus, redCarrier,
			teamgame.blueStatus, blueCarrier ) );
	}
#ifdef MISSIONPACK
	else if ( g_gametype.integer == GT_1FCTF ) {
		int carrier = Team_GetFlagCarrier( PW_NEUTRALFLAG );
		trap_Cvar_Set( "g_objStatus", va( "%d:%d",
			teamgame.flagStatus, carrier ) );
	}
#endif
}


static void G_WarmupEnd( void ) 
{
	gclient_t *client;
	gentity_t *ent;
	int i, t;

	// remove corpses
	ClearBodyQue();

	// return flags
	Team_ResetFlags();

	memset( level.teamScores, 0, sizeof( level.teamScores ) );

	level.warmupTime = 0;
	level.startTime = level.time;

	G_LogPrintf( "WarmupEnd:\n" );
	G_LogPrintf( "MatchState: active\n" );
	G_UpdateMatchStateCvars();

	trap_SetConfigstring( CS_SCORES1, "0" );
	trap_SetConfigstring( CS_SCORES2, "0" );
	trap_SetConfigstring( CS_WARMUP, "" );
	trap_SetConfigstring( CS_LEVEL_START_TIME, va( "%i", level.startTime ) );
	
	client = level.clients;
	for ( i = 0; i < level.maxclients; i++, client++ ) {
		
		if ( client->pers.connected != CON_CONNECTED )
			continue;

		// reset player awards
		client->ps.persistant[PERS_IMPRESSIVE_COUNT] = 0;
		client->ps.persistant[PERS_EXCELLENT_COUNT] = 0;
		client->ps.persistant[PERS_DEFEND_COUNT] = 0;
		client->ps.persistant[PERS_ASSIST_COUNT] = 0;
		client->ps.persistant[PERS_GAUNTLET_FRAG_COUNT] = 0;

		client->ps.persistant[PERS_SCORE] = 0;
		client->ps.persistant[PERS_CAPTURES] = 0;

		client->ps.persistant[PERS_ATTACKER] = ENTITYNUM_NONE;
		client->ps.persistant[PERS_ATTACKEE_ARMOR] = 0;
		client->damage.enemy = client->damage.team = 0;
		client->damagePlumCount = 0;

		client->ps.stats[STAT_CLIENTS_READY] = 0;
		client->ps.stats[STAT_HOLDABLE_ITEM] = 0;

		memset( &client->ps.powerups, 0, sizeof( client->ps.powerups ) );

		ClientUserinfoChanged( i ); // set max.health etc.

		if ( client->sess.sessionTeam != TEAM_SPECTATOR ) {
			ClientSpawn( level.gentities + i );
		}

		trap_SendServerCommand( i, "map_restart" );
	}

	// respawn items, remove projectiles, etc.
	ent = level.gentities + MAX_CLIENTS;
	for ( i = MAX_CLIENTS; i < level.num_entities ; i++, ent++ ) {

		if ( !ent->inuse || ent->freeAfterEvent )
			continue;

		if ( ent->tag == TAG_DONTSPAWN ) {
			ent->nextthink = 0;
			continue;
		}

		if ( ent->s.eType == ET_ITEM && ent->item ) {

			// already processed in Team_ResetFlags()
			if ( ent->item->giTag == PW_NEUTRALFLAG || ent->item->giTag == PW_REDFLAG || ent->item->giTag == PW_BLUEFLAG )
				continue;

			// remove dropped items
			if ( ent->flags & FL_DROPPED_ITEM ) {
				ent->nextthink = level.time;
				continue;
			}

			// respawn picked up items
			t = SpawnTime( ent, qtrue );
			if ( t != 0 ) {
				// hide items with defined spawn time
				ent->s.eFlags |= EF_NODRAW;
				ent->r.svFlags |= SVF_NOCLIENT;
				ent->r.contents = 0;
				ent->activator = NULL;
				ent->think = RespawnItem;
			} else {
				t = FRAMETIME;
				if ( ent->activator ) {
					ent->activator = NULL;
					ent->think = RespawnItem;
				}
			}
			if ( ent->random ) {
				t += (crandom() * ent->random) * 1000;
				if ( t < FRAMETIME ) {
					t = FRAMETIME;
				}
			}
			ent->nextthink = level.time + t;

		} else if ( ent->s.eType == ET_MISSILE ) {
			// remove all launched missiles
			G_FreeEntity( ent );
		}
	}
}


/*
========================================================================

FUNCTIONS CALLED EVERY FRAME

========================================================================
*/


/*
=============
CheckTournament

Once a frame, check for changes in tournement player state
=============
*/
static void CheckTournament( void ) {

	// check because we run 3 game frames before calling Connect and/or ClientBegin
	// for clients on a map_restart
	if ( level.numPlayingClients == 0 ) {
		return;
	}

	if ( g_gametype.integer == GT_TOURNAMENT ) {

		// pull in a spectator if needed
		if ( level.numPlayingClients < 2 ) {
			AddTournamentPlayer();
		}

		// if we don't have two players, go back to "waiting for players"
		if ( level.numPlayingClients != 2 ) {
			if ( level.warmupTime != -1 ) {
				level.warmupTime = -1;
				trap_SetConfigstring( CS_WARMUP, va("%i", level.warmupTime) );
				G_LogPrintf( "Warmup:\n" );
				G_LogPrintf( "MatchState: waiting\n" );
				G_UpdateMatchStateCvars();
			}
			return;
		}

		if ( level.warmupTime == 0 ) {
			return;
		}

		// if the warmup is changed at the console, restart it
		if ( g_warmup.modificationCount != level.warmupModificationCount ) {
			level.warmupModificationCount = g_warmup.modificationCount;
			level.warmupTime = -1;
		}

		// if all players have arrived, start the countdown
		if ( level.warmupTime < 0 ) {
			if ( level.numPlayingClients == 2 ) {
				if ( g_warmup.integer > 0 ) {
					level.warmupTime = level.time + g_warmup.integer * 1000;
					G_LogPrintf( "Warmup: %d\n", g_warmup.integer );
					G_LogPrintf( "MatchState: warmup %d\n", g_warmup.integer );
				} else {
					level.warmupTime = 0;
					level.startTime = level.time;
					G_LogPrintf( "WarmupEnd:\n" );
					G_LogPrintf( "MatchState: active\n" );
				}

				trap_SetConfigstring( CS_WARMUP, va("%i", level.warmupTime) );
				G_UpdateMatchStateCvars();
			}
			return;
		}

		// if the warmup time has counted down, restart
		if ( level.time > level.warmupTime ) {
			G_WarmupEnd();
			return;
		}
	} else if ( g_gametype.integer != GT_SINGLE_PLAYER && level.warmupTime != 0 ) {
		int		counts[TEAM_NUM_TEAMS];
		qboolean	notEnough = qfalse;

		if ( g_gametype.integer >= GT_TEAM ) {
			counts[TEAM_BLUE] = TeamConnectedCount( -1, TEAM_BLUE );
			counts[TEAM_RED] = TeamConnectedCount( -1, TEAM_RED );

			if (counts[TEAM_RED] < 1 || counts[TEAM_BLUE] < 1) {
				notEnough = qtrue;
			}
		} else if ( level.numPlayingClients < 2 ) {
			notEnough = qtrue;
		}

		if ( notEnough ) {
			if ( level.warmupTime != -1 ) {
				level.warmupTime = -1;
				trap_SetConfigstring( CS_WARMUP, va("%i", level.warmupTime) );
				G_LogPrintf( "Warmup:\n" );
				G_LogPrintf( "MatchState: waiting\n" );
				G_UpdateMatchStateCvars();
			}
			return; // still waiting for team members
		}

		if ( level.warmupTime == 0 ) {
			return;
		}

		// if the warmup is changed at the console, restart it
		if ( g_warmup.modificationCount != level.warmupModificationCount ) {
			level.warmupModificationCount = g_warmup.modificationCount;
			level.warmupTime = -1;
		}

		// if all players have arrived, start the countdown
		if ( level.warmupTime < 0 ) {
			if ( g_warmup.integer > 0 ) {
				level.warmupTime = level.time + g_warmup.integer * 1000;
				G_LogPrintf( "Warmup: %d\n", g_warmup.integer );
				G_LogPrintf( "MatchState: warmup %d\n", g_warmup.integer );
			} else {
				level.warmupTime = 0;
				level.startTime = level.time;
				G_LogPrintf( "WarmupEnd:\n" );
				G_LogPrintf( "MatchState: active\n" );
			}

			trap_SetConfigstring( CS_WARMUP, va("%i", level.warmupTime) );
			G_UpdateMatchStateCvars();
			return;
		}

		// if the warmup time has counted down, restart
		if ( level.time > level.warmupTime ) {
			G_WarmupEnd();
			return;
		}
	}
}


/*
==================
CheckVote
==================
*/
static void CheckVote( void ) {

	if ( level.voteExecuteTime ) {
		 if ( level.voteExecuteTime < level.time ) {
			level.voteExecuteTime = 0;
			// Log exit with scores before executing map-changing votes
			if ( !Q_strncmp( level.voteString, "map ", 4 ) ||
				 !Q_strncmp( level.voteString, "g_gametype ", 11 ) ) {
				LogExit( "Vote passed." );
			}
			trap_SendConsoleCommand( EXEC_APPEND, va( "%s\n", level.voteString ) );
		 }
		 return;
	}

	if ( !level.voteTime ) {
		return;
	}

	if ( level.time - level.voteTime >= VOTE_TIME ) {
		G_BroadcastServerCommand( -1, "print \"Vote failed.\n\"" );
	} else {
		// ATVI Q3 1.32 Patch #9, WNF
		if ( level.voteYes > level.numVotingClients/2 ) {
			// execute the command, then remove the vote
			G_BroadcastServerCommand( -1, "print \"Vote passed.\n\"" );
			level.voteExecuteTime = level.time + 3000;
		} else if ( level.voteNo >= level.numVotingClients/2 ) {
			// same behavior as a timeout
			G_BroadcastServerCommand( -1, "print \"Vote failed.\n\"" );
		} else {
			// still waiting for a majority
			return;
		}
	}

	level.voteTime = 0;
	trap_SetConfigstring( CS_VOTE_TIME, "" );
	trap_SetConfigstring( CS_VOTE_CALLER, "" );
}


/*
==================
PrintTeam
==================
*/
static void PrintTeam( team_t team, const char *message ) {
	int i;

	for ( i = 0 ; i < level.maxclients ; i++ ) {
		if ( level.clients[i].sess.sessionTeam != team )
			continue;
		if ( level.clients[i].pers.connected != CON_CONNECTED )
			continue;
		trap_SendServerCommand( i, message );
	}
}


/*
==================
SetLeader
==================
*/
void SetLeader( team_t team, int client ) {
	int i;

	if ( level.clients[client].pers.connected == CON_DISCONNECTED ) {
		PrintTeam( team, va("print \"%s "S_COLOR_STRIP"is not connected\n\"", level.clients[client].pers.netname) );
		return;
	}
	if (level.clients[client].sess.sessionTeam != team) {
		PrintTeam( team, va("print \"%s "S_COLOR_STRIP"is not on the team anymore\n\"", level.clients[client].pers.netname) );
		return;
	}
	for ( i = 0 ; i < level.maxclients ; i++ ) {
		if (level.clients[i].sess.sessionTeam != team)
			continue;
		if (level.clients[i].sess.teamLeader) {
			level.clients[i].sess.teamLeader = qfalse;
			ClientUserinfoChanged( i );
		}
	}
	level.clients[client].sess.teamLeader = qtrue;
	ClientUserinfoChanged( client );
	PrintTeam( team, va("print \"%s "S_COLOR_STRIP"is the new team leader\n\"", level.clients[client].pers.netname) );
}


/*
==================
CheckTeamLeader
==================
*/
void CheckTeamLeader( team_t team ) {
	int i;
	int	max_score, max_id;
	int	max_bot_score, max_bot_id;

	for ( i = 0 ; i < level.maxclients ; i++ ) {

		if ( level.clients[i].sess.sessionTeam != team || level.clients[i].pers.connected == CON_DISCONNECTED )
			continue;

		if ( level.clients[i].sess.teamLeader )
			return;
	}

	// no leaders? find player with highest score
	max_score = SHRT_MIN;
	max_id = -1;
	max_bot_score = SHRT_MIN;
	max_bot_id = -1;

	for ( i = 0 ; i < level.maxclients ; i++ ) {

		if ( level.clients[i].sess.sessionTeam != team )
			continue;

		if ( g_entities[i].r.svFlags & SVF_BOT ) {
			if ( level.clients[i].ps.persistant[PERS_SCORE] > max_bot_score ) {
				max_bot_score = level.clients[i].ps.persistant[PERS_SCORE];
				max_bot_id = i;
			}
		} else {
			if ( level.clients[i].ps.persistant[PERS_SCORE] > max_score ) {
				max_score = level.clients[i].ps.persistant[PERS_SCORE];
				max_id = i;
			}
		}
	}

	if ( max_id != -1 ) {
		SetLeader( team, max_id ); 
		return;
	}

	if ( max_bot_id != -1 ) {
		SetLeader( team, max_bot_id );
		return;
	}
}


/*
==================
CheckTeamVote
==================
*/
static void CheckTeamVote( team_t team ) {
	int cs_offset;

	if ( team == TEAM_RED )
		cs_offset = 0;
	else if ( team == TEAM_BLUE )
		cs_offset = 1;
	else
		return;

	if ( !level.teamVoteTime[cs_offset] ) {
		return;
	}
	if ( level.time - level.teamVoteTime[cs_offset] >= VOTE_TIME ) {
		G_BroadcastServerCommand( -1, "print \"Team vote failed.\n\"" );
	} else {
		if ( level.teamVoteYes[cs_offset] > level.numteamVotingClients[cs_offset]/2 ) {
			// execute the command, then remove the vote
			G_BroadcastServerCommand( -1, "print \"Team vote passed.\n\"" );
			//
			if ( !Q_strncmp( "leader", level.teamVoteString[cs_offset], 6) ) {
				//set the team leader
				SetLeader(team, atoi(level.teamVoteString[cs_offset] + 7));
			}
			else {
				trap_SendConsoleCommand( EXEC_APPEND, va("%s\n", level.teamVoteString[cs_offset] ) );
			}
		} else if ( level.teamVoteNo[cs_offset] >= level.numteamVotingClients[cs_offset]/2 ) {
			// same behavior as a timeout
			G_BroadcastServerCommand( -1, "print \"Team vote failed.\n\"" );
		} else {
			// still waiting for a majority
			return;
		}
	}
	level.teamVoteTime[cs_offset] = 0;
	trap_SetConfigstring( CS_TEAMVOTE_TIME + cs_offset, "" );
	trap_SetConfigstring( CS_TEAMVOTE_CALLER + cs_offset, "" );
}


/*
==================
CheckCvars
==================
*/
void CheckCvars( void ) {
	static int lastPasswordMod = -1;

	if ( lastPasswordMod != g_password.modificationCount ) {
		lastPasswordMod = g_password.modificationCount;
		if ( g_password.string[0] && Q_stricmp( g_password.string, "none" ) != 0 ) {
			trap_Cvar_Set( "g_needpass", "1" );
		} else {
			trap_Cvar_Set( "g_needpass", "0" );
		}
	}
}


/*
=============
G_RunThink

Runs thinking code for this frame if necessary
=============
*/
void G_RunThink( gentity_t *ent ) {
	int	thinktime;

	thinktime = ent->nextthink;
	if (thinktime <= 0) {
		return;
	}
	if (thinktime > level.time) {
		return;
	}
	
	ent->nextthink = 0;
	if ( !ent->think ) {
		G_Error ( "NULL ent->think");
	} else {
		ent->think (ent);
	}
}


/*
================
G_RunFrame

Advances the non-player objects in the world
================
*/
static void G_RunFrame( int levelTime ) {
	int			i;
	gentity_t	*ent;
	gclient_t	*client;
	static	gentity_t *missiles[ MAX_GENTITIES - MAX_CLIENTS ];
	int		numMissiles;
	
	// if we are waiting for the level to restart, do nothing
	if ( level.restarted ) {
		return;
	}

	level.framenum++;
	level.previousTime = level.time;
	level.time = levelTime;
	level.msec = level.time - level.previousTime;

	// get any cvar changes
	G_UpdateCvars();

	// update level time cvar once per second for external stats tools
	if ( level.time / 1000 != level.previousTime / 1000 ) {
		trap_Cvar_Set( "g_levelTime", va( "%d", level.time ) );
	}

	numMissiles = 0;

	//
	// go through all allocated objects
	//
	ent = &g_entities[0];
	for (i=0 ; i<level.num_entities ; i++, ent++) {
		if ( !ent->inuse ) {
			continue;
		}

		// clear events that are too old
		if ( level.time - ent->eventTime > EVENT_VALID_MSEC ) {
			if ( ent->s.event ) {
				ent->s.event = 0;	// &= EV_EVENT_BITS;
				if ( ent->client ) {
					ent->client->ps.externalEvent = 0;
					// predicted events should never be set to zero
					//ent->client->ps.events[0] = 0;
					//ent->client->ps.events[1] = 0;
				}
			}
			if ( ent->freeAfterEvent ) {
				// tempEntities or dropped items completely go away after their event
				G_FreeEntity( ent );
				continue;
			} else if ( ent->unlinkAfterEvent ) {
				// items that will respawn will hide themselves after their pickup event
				ent->unlinkAfterEvent = qfalse;
				trap_UnlinkEntity( ent );
			}
		}

		// temporary entities don't think
		if ( ent->freeAfterEvent ) {
			continue;
		}

		if ( !ent->r.linked && ent->neverFree ) {
			continue;
		}

		if ( ent->s.eType == ET_MISSILE ) {
			// queue for unlagged pass
			missiles[ numMissiles ] = ent;
			numMissiles++;
			continue;
		}

		if ( ent->s.eType == ET_ITEM || ent->physicsObject ) {
			G_RunItem( ent );
			continue;
		}

		if ( ent->s.eType == ET_MOVER ) {
			G_RunMover( ent );
			continue;
		}

		if ( i < MAX_CLIENTS ) {
			client = ent->client;
			client->sess.spectatorTime += level.msec; 
			if ( client->pers.connected == CON_CONNECTED )
				G_RunClient( ent );
			continue;
		}

		G_RunThink( ent );
	}

	if ( numMissiles ) {
		// unlagged
		G_TimeShiftAllClients( level.previousTime, NULL );
		// run missiles
		for ( i = 0; i < numMissiles; i++ )
			G_RunMissile( missiles[ i ] );
		// unlagged
		G_UnTimeShiftAllClients( NULL );
	}

	// perform final fixups on the players
	ent = &g_entities[0];
	for (i = 0 ; i < level.maxclients ; i++, ent++ ) {
		if ( ent->inuse ) {
			ClientEndFrame( ent );
		}
	}

	// see if it is time to do a tournement restart
	CheckTournament();

	// see if it is time to end the level
	CheckExitRules();

	// update to team status?
	CheckTeamStatus();

#ifdef MISSIONPACK
	// Coalesced obelisk-attack indicator: emit Stop after the quiet window.
	Team_CheckObeliskAttacks();
#endif

	// cancel vote if timed out
	CheckVote();

	// check team votes
	CheckTeamVote( TEAM_RED );
	CheckTeamVote( TEAM_BLUE );

	// for tracking changes
	CheckCvars();

	// Trinity handshake: send pending challenges and kick clients
	// that don't respond to the protocol challenge within 10s.
	// Identity verification (trinityVerified) is separate: set by
	// the trinity_auth_ok rcon, not by this loop.
	if ( g_trinityHandshake.integer ) {
		for ( i = 0; i < level.maxclients; i++ ) {
			gclient_t *cl = &level.clients[i];
			if ( cl->pers.connected != CON_CONNECTED ||
			     cl->sess.handshakeResponded ||
			     !cl->sess.handshakeTime ||
			     ( g_entities[i].r.svFlags & SVF_BOT ) ) {
				continue;
			}
			if ( cl->sess.handshakeTime < 0 ) {
				char hs_userinfo[MAX_INFO_STRING];
				// Negative = challenge not yet sent
				trap_SendServerCommand( i, va( "trinity_challenge %s", cl->sess.handshakeNonce ) );
				trap_GetUserinfo( i, hs_userinfo, sizeof( hs_userinfo ) );
				G_LogPrintf( "TrinityChallenge: %i %s %s\n", i,
					Info_ValueForKey( hs_userinfo, "cl_guid" ),
					cl->sess.handshakeNonce );
				cl->sess.handshakeTime = level.time;
				G_LogPrintf( "TrinityChallengeSent: %i (time=%i)\n", i, level.time );
			} else if ( level.time - cl->sess.handshakeTime > 10000 ) {
				G_LogPrintf( "TrinityTimeout: %i (time=%i hstime=%i)\n", i, level.time, cl->sess.handshakeTime );
				trap_DropClient( i, "Trinity handshake timed out" );
			}
		}
	}

	// Trinity announcements: emit any queued join broadcasts. Deferred
	// from ClientBegin so the local client on a listen server is past
	// its serverCommandSequence baseline by the time commands fire.
	G_TrinityProcessAnnouncements();

	if (g_listEntity.integer) {
		for (i = 0; i < MAX_GENTITIES; i++) {
			G_Printf("%4i: %s\n", i, g_entities[i].classname);
		}
		trap_Cvar_Set("g_listEntity", "0");
	}

	// unlagged
	level.frameStartTime = trap_Milliseconds();
}
