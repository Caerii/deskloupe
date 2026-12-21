# winget manifest

The three files in [`winget/`](winget/) (`Caerii.DeskLoupe.yaml`,
`.installer.yaml` and `.locale.en-US.yaml`) are a multi-file winget manifest (schema 1.6) for package `Caerii.DeskLoupe`. The
installer is the portable `DeskLoupe.exe` inside the release zip, exposed as the
command `deskloupe`.

## Updating for a release

1. Push the tag (`vX.Y.Z`). The release workflow publishes
   `DeskLoupe-X.Y.Z-x64.zip` and `SHA256SUMS.txt`.
2. In all three files set `PackageVersion` to `X.Y.Z`, and in the installer file
   update `InstallerUrl` and set `InstallerSha256` to the hash of the zip from
   `SHA256SUMS.txt`.
3. Validate locally: `winget validate --manifest packaging\winget` (the folder
   must hold only the manifest files, which is why these notes live outside it). To try it:
   `winget settings --enable LocalManifestFiles`, then
   `winget install --manifest packaging\winget`.

## Submitting

Either use wingetcreate, which fills in the hash for you:

    wingetcreate update Caerii.DeskLoupe --version X.Y.Z --urls https://github.com/Caerii/deskloupe/releases/download/vX.Y.Z/DeskLoupe-X.Y.Z-x64.zip --submit

(the first submission uses `wingetcreate new <url>` instead), or fork
`microsoft/winget-pkgs` and open a pull request adding the three files under
`manifests/c/Caerii/DeskLoupe/X.Y.Z/`. Nothing here submits anything by itself.
