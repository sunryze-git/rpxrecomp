# Updating the Windows dependencies

Use a local copy of [ucrt64.db](https://repo.msys2.org/mingw/ucrt64/ucrt64.db) to refresh the lock.
Record the database checksum with the update. From the repository root run

```sh
python3 packaging/windows/lock.py build/windows/packages/ucrt64.db > build/windows/ucrt64.lock &&
    mv build/windows/ucrt64.lock packaging/windows/ucrt64.lock
```

The resolver follows dependencies and virtual package names. An unresolved name stops the update.
Keep both Qt packages at the version of the Linux Qt tools in [tools.nix](tools.nix).
Check the changed filenames and hashes, then follow the [Windows build and tests](../../docs/usage.md#windows).

The initial database had SHA-256 `0dcbeb9ae92b0f5b776bb60dc51b9f84a7240c54967f70a8cf27831cfd7d16ac`.
