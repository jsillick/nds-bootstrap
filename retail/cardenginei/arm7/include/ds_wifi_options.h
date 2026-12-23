// SPDX-License-Identifier: GPL-3.0-or-later
// The Wi-Fi options for DS games, in one small file on the SD card (DSW_OPTIONS_FILE). Rosalina and TWiLight Menu++
// change it, and whatever starts a game reads it right before, every time: Luma3DS for the DS launcher of the 3DS,
// nds-bootstrap, TWiLight Menu++'s cartridge launcher and hiyaCFW. Each copies this file. A missing or unreadable file
// means that everything is off, and an option is off when the one that it needs is off.
//
//   [wifi]
//   modern_wifi = 1
//   tunneling = 0
//   remote_input = 0
#pragma once

#include <stdint.h>

#define DSW_OPTIONS_FILE      "/_nds/wifi_options.ini" // After the SD card's device, for example "sd:" or "sdmc:".
#define DSW_OPTIONS_MAX_SIZE  (1024u)                  // Longer files are read up to here.

#define DSW_OPT_MODERN_WIFI   (1u << 0) // The Wi-Fi core: Nintendo WFC over WPA and WPA2.
#define DSW_OPT_TUNNELING     (1u << 1) // Local wireless over the network. Needs DSW_OPT_MODERN_WIFI.
#define DSW_OPT_REMOTE_INPUT  (1u << 2) // Controls from another device. Needs DSW_OPT_TUNNELING.
#define DSW_OPT_COUNT         (3u)

// The key of option number k in the file.
static inline const char *dswOptionKey(uint32_t k)
{
	return k == 0 ? "modern_wifi" : k == 1 ? "tunneling" : "remote_input";
}

// Clears the options whose requirement is off.
static inline uint32_t dswFixOptions(uint32_t options)
{
	if(!(options & DSW_OPT_MODERN_WIFI)) options &= ~DSW_OPT_TUNNELING;
	if(!(options & DSW_OPT_TUNNELING)) options &= ~DSW_OPT_REMOTE_INPUT;
	return options & ((1u << DSW_OPT_COUNT) - 1);
}

// Turns option on or off, with what it needs or what needs it.
static inline uint32_t dswSetOption(uint32_t options, uint32_t option, int on)
{
	if(on) return options | option | (option == DSW_OPT_REMOTE_INPUT ? DSW_OPT_TUNNELING : 0) |
	              (option & (DSW_OPT_TUNNELING | DSW_OPT_REMOTE_INPUT) ? DSW_OPT_MODERN_WIFI : 0);
	return dswFixOptions(options & ~option);
}

// The options in the text of the file. Lines are "key = 1" or "key = 0", others are ignored.
static inline uint32_t dswParseOptions(const char *text, uint32_t size)
{
	uint32_t options = 0, i = 0;
	while(i < size)
	{
		uint32_t end = i;
		while(end < size && text[end] != '\n' && text[end] != '\0') end++;
		while(i < end && (text[i] == ' ' || text[i] == '\t')) i++;
		for(uint32_t k = 0; k < DSW_OPT_COUNT; k++)
		{
			const char *key = dswOptionKey(k);
			uint32_t j = i;
			while(*key != '\0' && j < end && text[j] == *key) j++, key++;
			if(*key != '\0') continue;
			while(j < end && (text[j] == ' ' || text[j] == '\t')) j++;
			if(j >= end || text[j] != '=') continue;
			j++;
			while(j < end && (text[j] == ' ' || text[j] == '\t')) j++;
			if(j < end && (text[j] == '0' || text[j] == '1'))
			{
				uint32_t v = j + 1;
				while(v < end && (text[v] == ' ' || text[v] == '\t' || text[v] == '\r')) v++;
				if(v == end) options = (text[j] == '1' ? options | (1u << k) : options & ~(1u << k));
			}
		}
		if(end < size && text[end] == '\0') break;
		i = end + 1;
	}
	return dswFixOptions(options);
}

// Writes the file's text for options to out, which needs DSW_OPTIONS_TEXT_SIZE bytes. Returns its length.
#define DSW_OPTIONS_TEXT_SIZE (128u)
static inline uint32_t dswFormatOptions(char *out, uint32_t options)
{
	static const char header[] = "[wifi]\n";
	uint32_t n = 0;
	options = dswFixOptions(options);
	for(const char *s = header; *s != '\0'; s++) out[n++] = *s;
	for(uint32_t k = 0; k < DSW_OPT_COUNT; k++)
	{
		for(const char *s = dswOptionKey(k); *s != '\0'; s++) out[n++] = *s;
		out[n++] = ' ';
		out[n++] = '=';
		out[n++] = ' ';
		out[n++] = (options & (1u << k)) ? '1' : '0';
		out[n++] = '\n';
	}
	out[n] = '\0';
	return n;
}
