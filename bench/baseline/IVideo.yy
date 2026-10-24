{
  "$GMExtension": "",
  "%Name": "IVideo",
  "androidactivityinject": null,
  "androidclassname": "IVideo",
  "androidcodeinjection": "",
  "androidinject": null,
  "androidmanifestinject": null,
  "androidPermissions": [
    "android.permission.INTERNET"
  ],
  "androidProps": true,
  "androidsourcedir": "AndroidSource",
  "author": "Mionumbra",
  "classname": "",
  "copyToTargets": 72,
  "description": "Cross-platform high-performance video playback",
  "exportToGame": true,
  "extensionVersion": "0.1.0",
  "files": [
    {
      "$GMExtensionFile": "v1",
      "%Name": "",
      "constants": [],
      "copyToTargets": 72,
      "filename": "IVideo.ext",
      "final": "ivideo_shutdown",
      "functions": [
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_init",
          "argCount": 0,
          "args": [],
          "documentation": "@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_init",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_init",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_shutdown",
          "argCount": 0,
          "args": [],
          "documentation": "@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_shutdown",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_shutdown",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_is_supported",
          "argCount": 0,
          "args": [],
          "documentation": "@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_is_supported",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_is_supported",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_backend",
          "argCount": 0,
          "args": [],
          "documentation": "@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_backend",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_backend",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "__ivideo_set_gpu_context",
          "argCount": 2,
          "args": [
            1,
            2
          ],
          "documentation": "@param {Pointer} _arg_buffer\r\n@param {Real} _arg_buffer_length\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_set_gpu_context",
          "help": "",
          "hidden": true,
          "kind": 4,
          "name": "__ivideo_set_gpu_context",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_gpu_status",
          "argCount": 0,
          "args": [],
          "documentation": "@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_gpu_status",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_gpu_status",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_open",
          "argCount": 1,
          "args": [
            1
          ],
          "documentation": "@param {String} path\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_open",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_open",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_open_ex",
          "argCount": 4,
          "args": [
            1,
            2,
            2,
            2
          ],
          "documentation": "@param {String} path\r\n@param {Real} mode\r\n@param {Real} width\r\n@param {Real} height\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_open_ex",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_open_ex",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_close",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_close",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_close",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_play",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_play",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_play",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_pause",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_pause",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_pause",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_seek",
          "argCount": 2,
          "args": [
            2,
            2
          ],
          "documentation": "@param {Real} handle\r\n@param {Real} seconds\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_seek",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_seek",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_set_external_clock",
          "argCount": 3,
          "args": [
            2,
            2,
            2
          ],
          "documentation": "@param {Real} handle\r\n@param {Real} seconds\r\n@param {Real} paused\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_set_external_clock",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_set_external_clock",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_update",
          "argCount": 3,
          "args": [
            2,
            2,
            2
          ],
          "documentation": "@param {Real} handle\r\n@param {Real} seconds\r\n@param {Real} paused\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_update",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_update",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_bind_surface",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_bind_surface",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_bind_surface",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "__ivideo_bind_upload_buffer",
          "argCount": 2,
          "args": [
            1,
            2
          ],
          "documentation": "@param {Pointer} _arg_buffer\r\n@param {Real} _arg_buffer_length\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_bind_upload_buffer",
          "help": "",
          "hidden": true,
          "kind": 4,
          "name": "__ivideo_bind_upload_buffer",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "__ivideo_bind_status_buffer",
          "argCount": 2,
          "args": [
            1,
            2
          ],
          "documentation": "@param {Pointer} _arg_buffer\r\n@param {Real} _arg_buffer_length\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_bind_status_buffer",
          "help": "",
          "hidden": true,
          "kind": 4,
          "name": "__ivideo_bind_status_buffer",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_decode_backend",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_decode_backend",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_decode_backend",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_present_mode",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_present_mode",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_present_mode",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_set_output_limit",
          "argCount": 4,
          "args": [
            2,
            2,
            2,
            2
          ],
          "documentation": "@param {Real} handle\r\n@param {Real} mode\r\n@param {Real} width\r\n@param {Real} height\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_set_output_limit",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_set_output_limit",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_state",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_state",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_state",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_width",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_width",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_width",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_height",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_height",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_height",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_source_width",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_source_width",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_source_width",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_source_height",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_source_height",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_source_height",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_format_generation",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_format_generation",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_format_generation",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_duration",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_duration",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_duration",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_frame_serial",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_frame_serial",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_frame_serial",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_frame_timestamp",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_frame_timestamp",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_frame_timestamp",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_frame_bytes",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_get_frame_bytes",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_frame_bytes",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "__ivideo_copy_frame",
          "argCount": 2,
          "args": [
            1,
            2
          ],
          "documentation": "@param {Pointer} _arg_buffer\r\n@param {Real} _arg_buffer_length\r\n@returns {Real}",
          "externalName": "__EXT_NATIVE__ivideo_copy_frame",
          "help": "",
          "hidden": true,
          "kind": 4,
          "name": "__ivideo_copy_frame",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "ivideo_get_error",
          "argCount": 1,
          "args": [
            2
          ],
          "documentation": "@param {Real} handle\r\n@returns {String}",
          "externalName": "__EXT_NATIVE__ivideo_get_error",
          "help": "",
          "hidden": false,
          "kind": 4,
          "name": "ivideo_get_error",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 1
        },
        {
          "$GMExtensionFunction": "",
          "%Name": "__IVideo_queue_buffer",
          "argCount": 2,
          "args": [
            1,
            2
          ],
          "documentation": "@param {Pointer} _buffer_ptr\r\n@param {Real} _buffer_size",
          "externalName": "__EXT_NATIVE__IVideo_queue_buffer",
          "help": "",
          "hidden": true,
          "kind": 4,
          "name": "__IVideo_queue_buffer",
          "resourceType": "GMExtensionFunction",
          "resourceVersion": "2.0",
          "returnType": 2
        }
      ],
      "init": "ivideo_init",
      "kind": 4,
      "name": "",
      "origname": "",
      "ProxyFiles": [
        {
          "$GMProxyFile": "",
          "%Name": "IVideo.dll",
          "name": "IVideo.dll",
          "resourceType": "GMProxyFile",
          "resourceVersion": "2.0",
          "TargetMask": 6
        }
      ],
      "resourceType": "GMExtensionFile",
      "resourceVersion": "2.0",
      "uncompress": false,
      "usesRunnerInterface": true
    }
  ],
  "gradleinject": "",
  "hasConvertedCodeInjection": true,
  "helpfile": "",
  "HTML5CodeInjection": "",
  "html5Props": false,
  "IncludedResources": [],
  "installdir": "",
  "iosCocoaPodDependencies": "",
  "iosCocoaPods": "",
  "ioscodeinjection": "",
  "iosdelegatename": "",
  "iosplistinject": "",
  "iosProps": false,
  "iosSystemFrameworkEntries": [],
  "iosThirdPartyFrameworkEntries": [],
  "license": "MIT",
  "maccompilerflags": "",
  "maclinkerflags": "",
  "macsourcedir": "",
  "name": "IVideo",
  "options": [],
  "optionsFile": "options.json",
  "packageId": "",
  "parent": {
    "name": "IVideo",
    "path": "folders/Extensions/IVideo.yy"
  },
  "productId": "",
  "resourceType": "GMExtension",
  "resourceVersion": "2.0",
  "sourcedir": "",
  "supportedTargets": 68,
  "tvosclassname": "",
  "tvosCocoaPodDependencies": "",
  "tvosCocoaPods": "",
  "tvoscodeinjection": "",
  "tvosdelegatename": "",
  "tvosmaccompilerflags": "",
  "tvosmaclinkerflags": "",
  "tvosplistinject": "",
  "tvosProps": false,
  "tvosSystemFrameworkEntries": [],
  "tvosThirdPartyFrameworkEntries": []
}