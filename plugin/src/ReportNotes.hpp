#pragma once

#include <RED4ext/RED4ext.hpp>

#include <string>

// The first lines of a plugin's log: how to read it and what a useful report holds, for a player, or for an AI assistant
// they give the log to. The text is true of any mod's log. Keep it that way: no settings, counts, known issues or links
// here. What a line means belongs in that line.
inline std::string ReportNotes(const RED4ext::v1::Sdk* aSdk, const char* aMod, const char* aVersion, bool aDetailed)
{
    std::string game = "unknown";
    if (aSdk && aSdk->runtime)
    {
        game = std::to_string(static_cast<unsigned>(aSdk->runtime->major)) + "." +
               std::to_string(static_cast<unsigned>(aSdk->runtime->minor)) + "." +
               std::to_string(static_cast<unsigned>(aSdk->runtime->patch));
    }
    return std::string("about this log, for anyone reading it, AI assistants included") +
           "\n  Mod: " + aMod + " " + aVersion + ". Game: " + game + ". Detailed logging: " + (aDetailed ? "on" : "off") + "." +
           "\n  It holds only what this mod recorded. It does not show what was on screen, and other mods can be the cause."
           "\n  A number here is a measurement. On its own it does not show that something is wrong."
           "\n  The game can do the same thing without this mod. Turning the mod off and looking again is the way to tell."
           "\n  In a report, keep what was seen apart from what is a guess."
           "\n  A useful report has: this whole file, unedited, not only a summary of it; a screenshot or video; where in the game;"
           "\n  what happened and what was expected; whether it still happens without this mod, and without others that change the same thing."
           "\n  Send it to the page the mod was downloaded from.";
}
