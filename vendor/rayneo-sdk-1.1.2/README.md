# RayNeo OpenXR ARDK 1.1.2 Vendor Libraries (Not Included)

To package a device-installable `rayneoDebug` or `rayneoRelease` APK for the RayNeo X3 Pro
(Android 12, OpenXR runtime `1.1.7.9`), obtain **RayNeo OpenXR ARDK 1.1.2** directly from
RayNeo's developer portal and place these two Android libraries in this directory:

- `vendor/rayneo-sdk-1.1.2/RayNeoSDK-client.aar`
- `vendor/rayneo-sdk-1.1.2/RayNeoOpenXRLoader.aar`

Inside the RayNeo ARDK Unity package, both files live under `OXR/Runtime/Plugins/Android/`.
Unity itself is not needed for this build.

## Verified SHA-256 Checksums

`app/build.gradle` (`verifyRayNeoVendorAars`) enforces these exact SHA-256 digests before
packaging any `rayneo` APK:

| File | SHA-256 |
| --- | --- |
| `RayNeoSDK-client.aar` | `7deab5b1754065106065a5eea1fdab9dbf58f75c7226c8a60bef737141f7b28f` |
| `RayNeoOpenXRLoader.aar` | `36c36d54603570fff2cc069f6c37c5398829990a082bdf204a12961febf76fab` |

You may place the AARs in another directory and pass `-PrayneoSdkDir=<path>` to Gradle.

**Do not commit or redistribute these files.** They are licensed under RayNeo's terms
(`OpenXR RAYNEO`), which do not permit redistribution.
