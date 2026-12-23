# Mario Kart 8 first launch

## Goal

Mario Kart 8 starts on the first launch, when no shader cache exists yet.

## Done criteria

1. The cause of the null read on a launch with empty shader caches is known, with evidence. Proof: written under Progress.
2. 10 of 10 launches with empty caches pass the point of the crash, against 3 of 3 crashes before. Proof: headless runs of the same recipe on both builds.
3. The fix handles the general cause, not this title. Launches with warm caches and one other title behave as before. Proof: a regression test with synthetic inputs where the cause allows, and headless runs.

`make test` passes on the final branch.

## Progress

Not started.

## Friction

## Later
