#pragma once

namespace rockjs {
class IncludedScripts;
bool terminalInput();
int runInteractive(IncludedScripts &, bool quickJSCompatibility);
} // namespace rockjs
