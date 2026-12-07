# FlatBuffers workflow

The schemas in `Schemas/FlatBuffers` are the source of truth. Generated headers are written to `Generated/FlatBuffers` and are not edited by hand.

## First-time setup

The Visual Studio project uses `Tools/FlatBuffers/flatc.exe` by default. To use another installation, set the MSBuild property `FLATBUFFERS_FLATC_EXECUTABLE` or the environment variable with the same name to the full path of a matching `flatc.exe`.

The repository currently expects FlatBuffers `25.12.19`; generated headers contain a compile-time version check.

## Manual generation

From the repository root:

```powershell
powershell.exe -ExecutionPolicy Bypass -File .\Tools\FlatBuffers\build_schema.ps1
```

The batch equivalent is:

```bat
Tools\FlatBuffers\build_schema.bat
```

Both commands use the same PowerShell implementation and fail with a clear
message when `flatc.exe` is unavailable. They discover every `.fbs` directly in
`Schemas/FlatBuffers` and generate all headers together. After successful
generation and output verification, orphaned `*_generated.h` headers are
removed; files with other names are preserved.

## Normal Visual Studio build

No manual generation is required. `GameEngine.vcxproj` runs the PowerShell
generator before C++ compilation and tracks the schema files, compiler and
schema-list manifest as inputs. Added, changed or removed schemas regenerate
the headers before the affected C++ files compile.

## Using the model serializer

```cpp
#include "Assets\\Model\\Serialization\\ModelSerializer.h"

Engine::Serialization::ModelSerializer serializer;
Engine::ModelResource model;

if (!serializer.save("Data/Characters/player.mdl", model))
    return false;

Engine::ModelResource loaded;
if (!serializer.load("Data/Characters/player.mdl", loaded))
    return false;
```

`ModelSerializer` converts between engine resource types and generated FlatBuffers types. It writes the `MODL` file identifier, schema version `1`, and model asset version `3`. Only version `3` is accepted. Current files use GUID-based material slots and embedded materials; the deprecated legacy `materials` field is not read or written. Loading verifies the identifier, FlatBuffers buffer, exact versions, required bounds, matrix sizes, and resource indices before returning data.

`MaterialSerializer` accepts only asset version `4`. It stores shader keywords as a bit mask and resolves texture paths relative to the owning asset; the deprecated string-keyword field is not read or written.

Asset paths should be project-relative or asset IDs, not absolute machine paths. `sourcePath` is stored as the model's generic path string and is not used to open files during deserialization.

Scene and Prefab serializers accept only the current asset version `1`, including the registered Tag name alongside its runtime ID.

Physics components use `Schemas/FlatBuffers/PhysicsComponent.fbs` and the shared helpers in `Source/Physics/Internal/PhysicsPayload.h`. Rigidbody, Collider, Character Controller, and Joint settings are stored in component payloads for both Scene and Prefab serialization. Joint references are stored by GameObject GUID and resolved after objects are instantiated. Mesh and Convex Collider payloads store project-relative `.physics` asset paths; those assets must be saved before the owning Scene or Prefab can be serialized. Only payload version `1` is accepted; empty version `0` Physics payloads are rejected.

## Schema evolution

Only append fields or tables. Do not change the meaning or type of an existing field and do not reuse removed fields. Increment the relevant asset or component payload version when its serialized format changes, and update `SerializationVersions.h`. Readers accept only the exact current version; older versions are rejected without migration.