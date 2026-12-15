/* SPDX-License-Identifier: GPL-2.0-or-later */

void AddSC_ai_companion();
void AddSC_ai_companion_commands();

// The core calls Add<folder name>Scripts(), with dashes as underscores, so the module folder
// must be called mod-ai-companion.
void Addmod_ai_companionScripts()
{
    AddSC_ai_companion();
    AddSC_ai_companion_commands();
}
