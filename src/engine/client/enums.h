/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#ifndef ENGINE_CLIENT_ENUMS_H
#define ENGINE_CLIENT_ENUMS_H

enum
{
	MAX_DUMMIES = 128, // 1 main + 127 dummies
	// BestClient code still uses NUM_DUMMIES (originally 2). Point it at the
	// Kinetix limit so all dummy-indexed arrays are large enough.
	NUM_DUMMIES = MAX_DUMMIES,
};

#endif
