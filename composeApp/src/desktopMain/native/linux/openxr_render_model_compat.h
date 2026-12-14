#pragma once

// XR_EXT_render_model and XR_EXT_interaction_render_model declarations from
// OpenXR 1.1.63. Ubuntu 24.04 ships OpenXR 1.0 headers while SteamVR exposes
// these runtime extensions. Calls are loaded through xrGetInstanceProcAddr.
#include <openxr/openxr.h>

#ifndef XR_EXT_uuid
#define XR_EXT_uuid 1
#define XR_EXT_uuid_SPEC_VERSION 1
#define XR_EXT_UUID_EXTENSION_NAME "XR_EXT_uuid"
#define XR_UUID_SIZE_EXT 16
typedef struct XrUuid { uint8_t data[XR_UUID_SIZE_EXT]; } XrUuid;
typedef XrUuid XrUuidEXT;
#endif

#ifndef XR_EXT_render_model
#define XR_EXT_render_model 1
#define XR_EXT_render_model_SPEC_VERSION 1
#define XR_EXT_RENDER_MODEL_EXTENSION_NAME "XR_EXT_render_model"
#define XR_NULL_RENDER_MODEL_ID_EXT 0
#define XR_MAX_RENDER_MODEL_ASSET_NODE_NAME_SIZE_EXT 64

XR_DEFINE_ATOM(XrRenderModelIdEXT)
XR_DEFINE_HANDLE(XrRenderModelEXT)
XR_DEFINE_HANDLE(XrRenderModelAssetEXT)

static constexpr XrStructureType XR_TYPE_RENDER_MODEL_CREATE_INFO_EXT = static_cast<XrStructureType>(1000300000);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_PROPERTIES_GET_INFO_EXT = static_cast<XrStructureType>(1000300001);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_PROPERTIES_EXT = static_cast<XrStructureType>(1000300002);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_SPACE_CREATE_INFO_EXT = static_cast<XrStructureType>(1000300003);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_STATE_GET_INFO_EXT = static_cast<XrStructureType>(1000300004);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_STATE_EXT = static_cast<XrStructureType>(1000300005);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_ASSET_CREATE_INFO_EXT = static_cast<XrStructureType>(1000300006);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_ASSET_DATA_GET_INFO_EXT = static_cast<XrStructureType>(1000300007);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_ASSET_DATA_EXT = static_cast<XrStructureType>(1000300008);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_GET_INFO_EXT = static_cast<XrStructureType>(1000300009);
static constexpr XrStructureType XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_EXT = static_cast<XrStructureType>(1000300010);

typedef struct XrRenderModelCreateInfoEXT {
    XrStructureType type; const void* XR_MAY_ALIAS next; XrRenderModelIdEXT renderModelId;
    uint32_t gltfExtensionCount; const char* const* gltfExtensions;
} XrRenderModelCreateInfoEXT;
typedef struct XrRenderModelPropertiesGetInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; } XrRenderModelPropertiesGetInfoEXT;
typedef struct XrRenderModelPropertiesEXT { XrStructureType type; void* XR_MAY_ALIAS next; XrUuidEXT cacheId; uint32_t animatableNodeCount; } XrRenderModelPropertiesEXT;
typedef struct XrRenderModelSpaceCreateInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; XrRenderModelEXT renderModel; } XrRenderModelSpaceCreateInfoEXT;
typedef struct XrRenderModelStateGetInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; XrTime displayTime; } XrRenderModelStateGetInfoEXT;
typedef struct XrRenderModelNodeStateEXT { XrPosef nodePose; XrBool32 isVisible; } XrRenderModelNodeStateEXT;
typedef struct XrRenderModelStateEXT { XrStructureType type; void* XR_MAY_ALIAS next; uint32_t nodeStateCount; XrRenderModelNodeStateEXT* nodeStates; } XrRenderModelStateEXT;
typedef struct XrRenderModelAssetCreateInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; XrUuidEXT cacheId; } XrRenderModelAssetCreateInfoEXT;
typedef struct XrRenderModelAssetDataGetInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; } XrRenderModelAssetDataGetInfoEXT;
typedef struct XrRenderModelAssetDataEXT { XrStructureType type; void* XR_MAY_ALIAS next; uint32_t bufferCapacityInput; uint32_t bufferCountOutput; uint8_t* buffer; } XrRenderModelAssetDataEXT;
typedef struct XrRenderModelAssetPropertiesGetInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; } XrRenderModelAssetPropertiesGetInfoEXT;
typedef struct XrRenderModelAssetNodePropertiesEXT { char uniqueName[XR_MAX_RENDER_MODEL_ASSET_NODE_NAME_SIZE_EXT]; } XrRenderModelAssetNodePropertiesEXT;
typedef struct XrRenderModelAssetPropertiesEXT { XrStructureType type; void* XR_MAY_ALIAS next; uint32_t nodePropertyCount; XrRenderModelAssetNodePropertiesEXT* nodeProperties; } XrRenderModelAssetPropertiesEXT;

typedef XrResult (XRAPI_PTR *PFN_xrCreateRenderModelEXT)(XrSession, const XrRenderModelCreateInfoEXT*, XrRenderModelEXT*);
typedef XrResult (XRAPI_PTR *PFN_xrDestroyRenderModelEXT)(XrRenderModelEXT);
typedef XrResult (XRAPI_PTR *PFN_xrGetRenderModelPropertiesEXT)(XrRenderModelEXT, const XrRenderModelPropertiesGetInfoEXT*, XrRenderModelPropertiesEXT*);
typedef XrResult (XRAPI_PTR *PFN_xrCreateRenderModelSpaceEXT)(XrSession, const XrRenderModelSpaceCreateInfoEXT*, XrSpace*);
typedef XrResult (XRAPI_PTR *PFN_xrCreateRenderModelAssetEXT)(XrSession, const XrRenderModelAssetCreateInfoEXT*, XrRenderModelAssetEXT*);
typedef XrResult (XRAPI_PTR *PFN_xrDestroyRenderModelAssetEXT)(XrRenderModelAssetEXT);
typedef XrResult (XRAPI_PTR *PFN_xrGetRenderModelAssetDataEXT)(XrRenderModelAssetEXT, const XrRenderModelAssetDataGetInfoEXT*, XrRenderModelAssetDataEXT*);
typedef XrResult (XRAPI_PTR *PFN_xrGetRenderModelAssetPropertiesEXT)(XrRenderModelAssetEXT, const XrRenderModelAssetPropertiesGetInfoEXT*, XrRenderModelAssetPropertiesEXT*);
typedef XrResult (XRAPI_PTR *PFN_xrGetRenderModelStateEXT)(XrRenderModelEXT, const XrRenderModelStateGetInfoEXT*, XrRenderModelStateEXT*);
#endif

#ifndef XR_EXT_interaction_render_model
#define XR_EXT_interaction_render_model 1
#define XR_EXT_interaction_render_model_SPEC_VERSION 1
#define XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME "XR_EXT_interaction_render_model"
static constexpr XrStructureType XR_TYPE_INTERACTION_RENDER_MODEL_IDS_ENUMERATE_INFO_EXT = static_cast<XrStructureType>(1000301000);
static constexpr XrStructureType XR_TYPE_INTERACTION_RENDER_MODEL_SUBACTION_PATH_INFO_EXT = static_cast<XrStructureType>(1000301001);
static constexpr XrStructureType XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT = static_cast<XrStructureType>(1000301002);
static constexpr XrStructureType XR_TYPE_INTERACTION_RENDER_MODEL_TOP_LEVEL_USER_PATH_GET_INFO_EXT = static_cast<XrStructureType>(1000301003);
typedef struct XrInteractionRenderModelIdsEnumerateInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; } XrInteractionRenderModelIdsEnumerateInfoEXT;
typedef struct XrInteractionRenderModelSubactionPathInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; } XrInteractionRenderModelSubactionPathInfoEXT;
typedef struct XrEventDataInteractionRenderModelsChangedEXT { XrStructureType type; const void* XR_MAY_ALIAS next; } XrEventDataInteractionRenderModelsChangedEXT;
typedef struct XrInteractionRenderModelTopLevelUserPathGetInfoEXT { XrStructureType type; const void* XR_MAY_ALIAS next; uint32_t topLevelUserPathCount; const XrPath* topLevelUserPaths; } XrInteractionRenderModelTopLevelUserPathGetInfoEXT;
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateInteractionRenderModelIdsEXT)(XrSession, const XrInteractionRenderModelIdsEnumerateInfoEXT*, uint32_t, uint32_t*, XrRenderModelIdEXT*);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateRenderModelSubactionPathsEXT)(XrRenderModelEXT, const XrInteractionRenderModelSubactionPathInfoEXT*, uint32_t, uint32_t*, XrPath*);
typedef XrResult (XRAPI_PTR *PFN_xrGetRenderModelPoseTopLevelUserPathEXT)(XrRenderModelEXT, const XrInteractionRenderModelTopLevelUserPathGetInfoEXT*, XrPath*);
#endif
