/* SPDX-License-Identifier: GPL-2.0-or-later */

void AddSC_ai_companion();

// The core calls Add<folder name>Scripts(), with dashes as underscores. Both spellings of the
// folder are provided so the module works whether it is cloned as mod-aicompanion or
// mod-ai-companion.
void Addmod_ai_companionScripts()
{
    AddSC_ai_companion();
}

void Addmod_aicompanionScripts()
{
    AddSC_ai_companion();
}
