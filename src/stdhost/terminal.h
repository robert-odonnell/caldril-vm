#pragma once

namespace caldril::host {

// Enables character-at-a-time console input without echo when stdin is a
// terminal. The original mode is restored automatically at process exit.
void enableRawConsoleIfTerminal();

// True when standard input and standard output are both a terminal.
bool standardStreamsAreTerminal();

// Puts the standard input and output streams into binary mode, so that a byte
// written is the byte that leaves and a byte read is the byte that arrived.
// Windows otherwise opens them in text mode and rewrites every line ending in
// transit, which corrupts a byte-counted protocol. Does nothing elsewhere,
// where the streams are already binary.
void useBinaryStandardStreams();

} // namespace caldril::host
