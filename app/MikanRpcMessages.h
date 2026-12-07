#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The JSON-RPC messages MikanTap trades with a MikanXR editor, as pure functions
// over text. Nothing here sends, receives or keeps state.
//
// Every request is a JSON-RPC 2.0 object:
//   {"jsonrpc":"2.0","method":"<request struct name>","params":{...},"id":<n>}
// The params object holds every field of the editor's request struct, in the
// struct's field order, with enums written by name. The editor's reader fails a
// request that leaves a field out, so none may be dropped, even one that means
// nothing to MikanTap.

namespace mikantap::app
{
// The request names the editor lets a remote client call
constexpr const char* k_initClientMethod= "InitClientRequest";
constexpr const char* k_getComponentListMethod= "GetComponentListRequest";
constexpr const char* k_getCameraPropertiesMethod= "GetCameraProperties";
constexpr const char* k_allocateRenderTargetMethod= "AllocateCameraRenderTargetTextures";
constexpr const char* k_publishRenderTargetMethod= "PublishCameraRenderTargetTextures";
constexpr const char* k_freeRenderTargetMethod= "FreeCameraRenderTargetTextures";
constexpr const char* k_disposeClientMethod= "DisposeClientRequest";

// The editor's result name for a camera that has no video source
constexpr const char* k_noVideoSourceResult= "NoVideoSource";

// The event the editor sends a client as soon as its connection exists
constexpr const char* k_connectedEventMethod= "MikanConnectedEvent";

// What the editor is told about this client in InitClientRequest. The editor
// keys the client by clientId: it is what a person picks in the editor's Client
// Texture Source, and it names the client's color buffer.
struct RpcClientInfo
{
	std::string clientId;
	std::string engineName;
	std::string engineVersion;
	std::string applicationName;
	std::string applicationVersion;
};

// The requests, one builder each. requestId is the JSON-RPC id the response
// will carry back.
std::string makeInitClientRequest(int64_t requestId, const RpcClientInfo& info);
// Asks for the ids of every camera in the editor's project
std::string makeGetComponentListRequest(int64_t requestId);
std::string makeGetCameraPropertiesRequest(int64_t requestId, int cameraId);
// A color-only render target of 8-bit RGBA, width by height
std::string makeAllocateRenderTargetRequest(int64_t requestId, int cameraId, int width, int height);
// Tells the editor a new picture is on its way. MikanTap always sends frame
// index -1: its pictures are not paired with the editor's video frames.
std::string makePublishRenderTargetRequest(int64_t requestId, int cameraId);
std::string makeFreeRenderTargetRequest(int64_t requestId, int cameraId);
std::string makeDisposeClientRequest(int64_t requestId, const std::string& clientId);

enum class RpcFrameKind
{
	// The answer to a request that succeeded
	result,
	// The answer to a request that failed
	error,
	// A message from the editor that answers nothing
	event,
	// Not JSON, or JSON that is none of the above
	invalid,
};

// One message from the editor, sorted out
struct RpcFrame
{
	RpcFrameKind kind= RpcFrameKind::invalid;
	// The id of the request a result or an error answers. An error about a
	// message the editor could not read at all has no id.
	bool hasId= false;
	int64_t id= 0;
	// An event's name
	std::string method;
	// A result's result object, or an event's params object, as JSON text
	std::string payloadJson;
	// An error's JSON-RPC code and message, and the editor's result name from
	// error.data.resultCode, such as "InvalidCameraID"
	int errorCode= 0;
	std::string errorMessage;
	std::string resultCode;
};

RpcFrame parseRpcFrame(const std::string& text);

// The ids in a GetComponentListRequest result. False when the result is not
// the shape the editor sends.
bool readComponentIdList(const std::string& resultJson, std::vector<int>& outIds);

// What MikanTap reads out of a GetCameraProperties result
struct CameraProperties
{
	int cameraId= -1;
	// The size the camera asks a client to render at. MikanTap sends its
	// picture at the picture's own size, so this is only shown to the person.
	int pixelWidth= 0;
	int pixelHeight= 0;
	// Whether a compositor is running for the camera, so that it shows what
	// this client sends
	bool isCompositorRunning= false;
};

bool readCameraProperties(const std::string& resultJson, CameraProperties& outProperties);
} // namespace mikantap::app
