# Setup help, messages and docs

## Goal

A new player can get from the README to a first game, and every message says what to do next.

## Done criteria

1. The README tells a player what Cafe needs and links one page that says which console folders are needed, where each goes, what the decrypted firmware is and that games need a ticket from the dump. It holds no keys and no Nintendo files. Setup step 1 links to it. Proof: read against setup.sh and nandstore.cpp.
2. Setup says that the dump and firmware must be kept, if compiling still needs them. The missing ticket message fits where it is shown. Proof: window_test or nandstore_test.
3. Games see local time, and a clock set by the player is still set at the next start. Proof: a test with a fixed time zone and offset.
4. Crash and graphics failure messages say in words what happened, with addresses and signals only under Details. Proof: crash report tests.
5. Restoring rendering defaults leaves Internet access alone. Discord stops showing a game when it ends. Proof: unit tests.
6. One name for the storage and for games across the app, no developer jargon in settings a player sees, small text at 4.5:1 or better, and names for screen readers on the library grid and repeated buttons. Proof: the diff, computed contrast and window_test.
7. README, usage and graphics pages match the app's options, page names and button names. Proof: each claim checked against the code.

`make test` passes on the final branch.

## Progress

Not started.

## Friction

## Later
