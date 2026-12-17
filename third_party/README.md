# third_party/UEVR

The release bundles praydog's UEVR, which is not stored in git. Before running `package.bat`, put these files from a UEVR build here:

```
UEVRInjector.exe  UEVRInjector.dll.config  UEVRBackend.dll  UEVRPluginNullifier.dll
LuaVR.dll  openvr_api.dll  openxr_loader.dll  revision.txt
```

The plugin was built and tested against UEVR nightly revision `4ee5c6b6162dee2291fc75f9dfc57667f6d45a2d`.
Get UEVR builds from https://github.com/praydog/UEVR-nightly/releases or https://github.com/praydog/UEVR/releases.
A newer nightly normally works, because the plugin uses UEVR's stable C plugin API.
