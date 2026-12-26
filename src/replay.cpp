// Replay.cpp
//

#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "coop.h"
#include "game.h"
#include "replay.h"

// Not in the original, see replay.h.

#define REPLAYTYPE		"DEMO"			// of the resources: their names are the numbers of the levels
#define REPLAYMAGIC		0x31504C52		// "RLP1"
#define MAXLEVELFILE	150000

#pragma pack(push, 1)

typedef struct
{
	DWORD	magic;
	DWORD	level;			// GetSum of the file of the level
	int		steps;			// how long it is
	int		size;			// of the messages, without the packing
}
ReplayHead;

#pragma pack(pop)

// When they are unpacked, each message has this in front of it.

typedef struct
{
	int		step;
	int		size;
	BOOL	bSure;
}
ReplayMessage;

static BYTE*	g_pReplay = NULL;		// the messages, one after the other
static int		g_replaySize;
static int		g_replayPos;
static int		g_replaySteps;
static int		g_replayMission = 0;
static BYTE*	g_pReplayLevel = NULL;
static int		g_replayLevelSize;

/////////////////////////////////////////////////////////////////////////////
// Unpacking

#define NBCONTEXT		0x2000
#define CHANCEBITS		12
#define CHANCESPEED		4

static const BYTE*	g_pIn;
static const BYTE*	g_pInEnd;
static DWORD		g_range, g_code;
static WORD*		g_pChance = NULL;

static BYTE InByte()
{
	return (g_pIn < g_pInEnd) ? *g_pIn++ : 0;
}

static int GetBit(WORD* pChance)
{
	DWORD	bound = (g_range >> CHANCEBITS) * *pChance;
	int		bit;

	if (g_code < bound)
	{
		g_range = bound;
		*pChance += ((1 << CHANCEBITS) - *pChance) >> CHANCESPEED;
		bit = 0;
	}
	else
	{
		g_code -= bound;
		g_range -= bound;
		*pChance -= *pChance >> CHANCESPEED;
		bit = 1;
	}
	while (g_range < 0x1000000)
	{
		g_range <<= 8;
		g_code = (g_code << 8) | InByte();
	}
	return bit;
}

static BYTE GetByte(int context)
{
	WORD*	pChance = &g_pChance[(context & (NBCONTEXT - 1)) << 8];
	int		i, node = 1;

	for (i = 0; i < 8; i++) node = node * 2 + GetBit(&pChance[node]);
	return (BYTE)node;
}

// The places of the players (CoopSample) are 16 numbers for each step.

enum { WAY_SAME, WAY_LINE, WAY_ICON };	// how the next number is guessed: like the last one, on the same way, or from the last one

typedef struct
{
	int		offset, size, way;
}
Field;

#define FIELD(name, way)	{ offsetof(CoopSample, name), sizeof(((CoopSample*)0)->name), way }

static const Field g_field[] =
{
	FIELD(time, WAY_LINE), FIELD(x, WAY_LINE), FIELD(y, WAY_LINE), FIELD(icon, WAY_ICON), FIELD(channel, WAY_SAME), FIELD(sec, WAY_SAME),
	FIELD(flags, WAY_SAME), FIELD(lift, WAY_SAME), FIELD(liftX, WAY_LINE), FIELD(liftY, WAY_LINE), FIELD(validX, WAY_SAME), FIELD(validY, WAY_SAME),
	FIELD(crate, WAY_SAME), FIELD(crateX, WAY_LINE), FIELD(lives, WAY_SAME), FIELD(emote, WAY_SAME), FIELD(emoteTime, WAY_LINE),
	FIELD(bodyLeft, WAY_SAME), FIELD(bodyTop, WAY_SAME), FIELD(bodyBottom, WAY_SAME)
};

#define NBFIELD			(sizeof(g_field) / sizeof(g_field[0]))
#define CONTEXTFIELD	0x400		// the ones before are for all the rest

typedef struct
{
	int		value[NBFIELD], before[NBFIELD], rest[NBFIELD];
}
Track;

static void GetSample(Track* pTrack, CoopSample* pSample)
{
	int		i, context, guess, number;

	for (i = 0; i < NBFIELD; i++)
	{
		guess = (g_field[i].way == WAY_SAME) ? pTrack->value[i] : (g_field[i].way == WAY_LINE) ? 2 * pTrack->value[i] - pTrack->before[i] : 0;
		context = CONTEXTFIELD + i * 0x140 + (((g_field[i].way == WAY_ICON) ? pTrack->value[i] : pTrack->rest[i]) & 0xff);
		number = GetByte(context);
		if (g_field[i].size > 1) number |= GetByte(CONTEXTFIELD + i * 0x140 + 0x100 + min(number, 0x3f)) << 8;
		pTrack->rest[i] = number;
		number += guess;
		pTrack->before[i] = pTrack->value[i];
		if (g_field[i].size == 1) pTrack->value[i] = (BYTE)number;
		else if (g_field[i].size == 2) pTrack->value[i] = (short)number;
		else pTrack->value[i] = (short)number;	// the step: no demo is that long
		memcpy((BYTE*)pSample + g_field[i].offset, &pTrack->value[i], g_field[i].size);
	}
}

static BOOL AddMessage(int step, const void* pData, int size, BOOL bSure)
{
	ReplayMessage	head = { step, size, bSure };

	if (g_replaySize < g_replayPos + (int)sizeof(head) + size) return FALSE;
	memcpy(g_pReplay + g_replayPos, &head, sizeof(head));
	memcpy(g_pReplay + g_replayPos + sizeof(head), pData, size);
	g_replayPos += sizeof(head) + size;
	return TRUE;
}

// What follows is one of these.

enum { ITEM_END, ITEM_STEP, ITEM_MESSAGE, ITEM_PLACES };

static BOOL Unpack()
{
	static BYTE		data[LINK_MAXSURE];
	static Track	track[MAXCOOP];
	CoopSample		sample[MAXCOOP];
	BYTE			player[MAXCOOP];
	int				i, nb, size, item, last = 0, step = -1;

	for (i = 0; i < NBCONTEXT << 8; i++) g_pChance[i] = 1 << (CHANCEBITS - 1);
	memset(track, 0, sizeof(track));
	g_range = 0xffffffff;
	for (i = 0; i < 4; i++) g_code = (g_code << 8) | InByte();
	g_replayPos = 0;

	while (TRUE)
	{
		item = GetByte(last);
		last = item & 3;
		switch (item)
		{
		case ITEM_END:
			return TRUE;

		case ITEM_STEP:
			step++;
			break;

		case ITEM_MESSAGE:
			size = GetByte(4);
			size |= GetByte(5) << 8;
			for (i = 0; i < size; i++) data[i] = GetByte(0x100 + min(i, 0x2ff));
			if (size == 0 || !AddMessage(step, data, size, TRUE)) return FALSE;
			break;

		case ITEM_PLACES:
			nb = GetByte(6);
			if (nb > MAXCOOP) return FALSE;
			for (i = 0; i < nb; i++)
			{
				player[i] = GetByte(8 + i);
				if (player[i] >= MAXCOOP) return FALSE;
				GetSample(&track[player[i]], &sample[i]);
			}
			size = CoopPackMoves(data, step, nb, player, sample);
			if (!AddMessage(step, data, size, FALSE)) return FALSE;
			break;

		default:
			return FALSE;
		}
	}
}

/////////////////////////////////////////////////////////////////////////////
// The recording that is shown

static DWORD GetSum(const BYTE* pData, int size)
{
	DWORD	sum = 0x811C9DC5;
	int		i;

	for (i = 0; i < size; i++) sum = (sum ^ pData[i]) * 0x01000193;
	return sum;
}

static BOOL ReadLevelFile(int mission)
{
	char	path[MAX_PATH];
	FILE*	file;

	GetWorldPath(path, mission);
	file = fopen(path, "rb");
	if (file == NULL) return FALSE;
	g_pReplayLevel = (BYTE*)malloc(MAXLEVELFILE);
	g_replayLevelSize = (g_pReplayLevel != NULL) ? fread(g_pReplayLevel, 1, MAXLEVELFILE, file) : 0;
	fclose(file);
	return g_replayLevelSize > 0;
}

BOOL ReplayOpen(int mission)
{
	HRSRC		hInfo = FindResourceA(NULL, MAKEINTRESOURCEA(mission), REPLAYTYPE);
	HGLOBAL		hData;
	ReplayHead	head;
	BOOL		bOK;
	int			size;

	ReplayClose();
	hData = (hInfo != NULL) ? LoadResource(NULL, hInfo) : NULL;
	g_pIn = (hData != NULL) ? (const BYTE*)LockResource(hData) : NULL;
	if (g_pIn == NULL) return FALSE;
	size = SizeofResource(NULL, hInfo);
	if (size < sizeof(head)) return FALSE;
	g_pInEnd = g_pIn + size;
	memcpy(&head, g_pIn, sizeof(head));
	g_pIn += sizeof(head);
	if (head.magic != REPLAYMAGIC || !ReadLevelFile(mission) || GetSum(g_pReplayLevel, g_replayLevelSize) != head.level)
	{
		ReplayClose();
		return FALSE;
	}

	g_replaySize = head.size;
	g_pReplay = (BYTE*)malloc(g_replaySize);
	g_pChance = (WORD*)malloc((NBCONTEXT << 8) * sizeof(WORD));
	bOK = (g_pReplay != NULL && g_pChance != NULL && Unpack());
	if (g_pChance != NULL) free(g_pChance);
	g_pChance = NULL;
	if (!bOK)
	{
		ReplayClose();
		return FALSE;
	}
	g_replaySize = g_replayPos;
	g_replayPos = 0;
	g_replaySteps = head.steps;
	g_replayMission = mission;
	return TRUE;
}

void ReplayClose()
{
	if (g_pReplay != NULL) free(g_pReplay);
	if (g_pReplayLevel != NULL) free(g_pReplayLevel);
	g_pReplay = g_pReplayLevel = NULL;
	g_replayMission = 0;
}

BOOL ReplayIsOn()
{
	return g_replayMission != 0;
}

int ReplayGetMission()
{
	return g_replayMission;
}

const BYTE* ReplayGetLevel(int* pSize)
{
	*pSize = g_replayLevelSize;
	return g_pReplayLevel;
}

BOOL ReplayGet(int step, BYTE* pData, int* pSize, BOOL* pbSure)
{
	ReplayMessage	head;

	if (g_pReplay == NULL || g_replayPos + (int)sizeof(head) > g_replaySize) return FALSE;
	memcpy(&head, g_pReplay + g_replayPos, sizeof(head));
	if (head.step > step + REPLAYLEAD || head.size > *pSize) return FALSE;
	memcpy(pData, g_pReplay + g_replayPos + sizeof(head), head.size);
	g_replayPos += sizeof(head) + head.size;
	*pSize = head.size;
	*pbSure = head.bSure;
	return TRUE;
}

BOOL ReplayIsOver(int step)
{
	return step >= g_replaySteps;
}
