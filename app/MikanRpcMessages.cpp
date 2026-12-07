#include "MikanRpcMessages.h"

#include <nlohmann/json.hpp>

namespace mikantap::app
{
namespace
{
// ordered_json keeps the keys in the order they are added, so each params
// object comes out in its struct's field order.
using Json= nlohmann::ordered_json;

// The editor's enum names for the values MikanTap sends. Each is a value of an
// enum in the editor's MikanCoreTypes.h, written by name.
constexpr const char* k_colorBufferRgba32= "RGBA32";
constexpr const char* k_depthBufferNone= "NODEPTH";
constexpr const char* k_shadowBufferNone= "NOSHADOW";
// The pictures arrive from memory, not from a graphics API's shared texture,
// which the editor's default UNKNOWN stands for.
constexpr const char* k_graphicsApiUnknown= "UNKNOWN";

// The two names the editor's camera system answers a component list for
constexpr const char* k_cameraSystemName= "CameraObjectSystem";
constexpr const char* k_cameraComponentClassName= "CameraComponent";

// The frame index of a client whose pictures are not paired with video frames
constexpr int64_t k_freeRunningFrameIndex= -1;

std::string makeRequest(int64_t requestId, const char* method, Json params)
{
	Json request;

	request["jsonrpc"]= "2.0";
	request["method"]= method;
	request["params"]= std::move(params);
	request["id"]= requestId;

	return request.dump();
}

// Reads an int field, false when it is missing or not an integer
bool readInt(const Json& object, const char* name, int& outValue)
{
	const auto field= object.find(name);

	if (field == object.end() || !field->is_number_integer())
	{
		return false;
	}

	outValue= field->get<int>();
	return true;
}
} // namespace

std::string makeInitClientRequest(int64_t requestId, const RpcClientInfo& info)
{
	// MikanClientInfo, every field in order. MikanTap has no XR device and no
	// depth, and sends 8-bit RGBA.
	Json clientInfo;

	clientInfo["clientId"]= info.clientId;
	clientInfo["engineName"]= info.engineName;
	clientInfo["engineVersion"]= info.engineVersion;
	clientInfo["applicationName"]= info.applicationName;
	clientInfo["applicationVersion"]= info.applicationVersion;
	clientInfo["xrDeviceName"]= "";
	clientInfo["graphicsAPI"]= k_graphicsApiUnknown;
	clientInfo["supportsRGB24"]= false;
	clientInfo["supportsRGBA32"]= true;
	clientInfo["supportsBGRA32"]= false;
	clientInfo["supportsDepth"]= false;

	Json params;
	params["clientInfo"]= std::move(clientInfo);

	return makeRequest(requestId, k_initClientMethod, std::move(params));
}

std::string makeGetComponentListRequest(int64_t requestId)
{
	Json params;

	params["ownerSystem"]= k_cameraSystemName;
	params["componentClassName"]= k_cameraComponentClassName;

	return makeRequest(requestId, k_getComponentListMethod, std::move(params));
}

std::string makeGetCameraPropertiesRequest(int64_t requestId, int cameraId)
{
	Json params;
	params["camera_id"]= cameraId;

	return makeRequest(requestId, k_getCameraPropertiesMethod, std::move(params));
}

std::string makeAllocateRenderTargetRequest(int64_t requestId, int cameraId, int width, int height)
{
	// MikanRenderTargetDescriptor, every field in order. Zero aux sizes mean
	// the same size as the color buffer, which does not matter with no depth
	// or shadow buffer.
	Json descriptor;

	descriptor["color_buffer_type"]= k_colorBufferRgba32;
	descriptor["depth_buffer_type"]= k_depthBufferNone;
	descriptor["shadow_buffer_type"]= k_shadowBufferNone;
	descriptor["width"]= width;
	descriptor["height"]= height;
	descriptor["aux_width"]= 0;
	descriptor["aux_height"]= 0;
	descriptor["graphicsAPI"]= k_graphicsApiUnknown;

	Json params;
	params["camera_id"]= cameraId;
	params["descriptor"]= std::move(descriptor);

	return makeRequest(requestId, k_allocateRenderTargetMethod, std::move(params));
}

std::string makePublishRenderTargetRequest(int64_t requestId, int cameraId)
{
	Json params;

	params["camera_id"]= cameraId;
	params["frame_index"]= k_freeRunningFrameIndex;

	return makeRequest(requestId, k_publishRenderTargetMethod, std::move(params));
}

std::string makeFreeRenderTargetRequest(int64_t requestId, int cameraId)
{
	Json params;
	params["camera_id"]= cameraId;

	return makeRequest(requestId, k_freeRenderTargetMethod, std::move(params));
}

std::string makeDisposeClientRequest(int64_t requestId, const std::string& clientId)
{
	Json params;
	params["clientId"]= clientId;

	return makeRequest(requestId, k_disposeClientMethod, std::move(params));
}

RpcFrame parseRpcFrame(const std::string& text)
{
	RpcFrame frame;
	// No exceptions: text that is not JSON parses to a "discarded" value.
	const Json message= Json::parse(text, nullptr, false);

	if (!message.is_object())
	{
		return frame;
	}

	const auto id= message.find("id");
	const auto method= message.find("method");
	const auto result= message.find("result");
	const auto error= message.find("error");

	if (id != message.end() && id->is_number_integer())
	{
		frame.hasId= true;
		frame.id= id->get<int64_t>();
	}

	// An event is a notification: a method and no id.
	if (method != message.end() && method->is_string() && id == message.end())
	{
		frame.kind= RpcFrameKind::event;
		frame.method= method->get<std::string>();

		const auto params= message.find("params");
		frame.payloadJson= params != message.end() ? params->dump() : "{}";
		return frame;
	}

	if (result != message.end() && frame.hasId)
	{
		frame.kind= RpcFrameKind::result;
		frame.payloadJson= result->dump();
		return frame;
	}

	// An error's id is null when the editor could not read the message at all.
	if (error != message.end() && error->is_object())
	{
		frame.kind= RpcFrameKind::error;

		const auto code= error->find("code");
		if (code != error->end() && code->is_number_integer())
		{
			frame.errorCode= code->get<int>();
		}

		const auto errorMessage= error->find("message");
		if (errorMessage != error->end() && errorMessage->is_string())
		{
			frame.errorMessage= errorMessage->get<std::string>();
		}

		const auto data= error->find("data");
		if (data != error->end() && data->is_object())
		{
			const auto resultCode= data->find("resultCode");
			if (resultCode != data->end() && resultCode->is_string())
			{
				frame.resultCode= resultCode->get<std::string>();
			}
		}

		return frame;
	}

	frame.hasId= false;
	return frame;
}

bool readComponentIdList(const std::string& resultJson, std::vector<int>& outIds)
{
	const Json result= Json::parse(resultJson, nullptr, false);

	outIds.clear();

	if (!result.is_object())
	{
		return false;
	}

	const auto list= result.find("componentIdList");
	if (list == result.end() || !list->is_array())
	{
		return false;
	}

	for (const Json& id : *list)
	{
		if (!id.is_number_integer())
		{
			return false;
		}

		outIds.push_back(id.get<int>());
	}

	return true;
}

bool readCameraProperties(const std::string& resultJson, CameraProperties& outProperties)
{
	const Json result= Json::parse(resultJson, nullptr, false);

	if (!result.is_object())
	{
		return false;
	}

	CameraProperties properties;

	if (!readInt(result, "camera_id", properties.cameraId))
	{
		return false;
	}

	const auto compositorRunning= result.find("compositor_running");
	if (compositorRunning != result.end() && compositorRunning->is_boolean())
	{
		properties.isCompositorRunning= compositorRunning->get<bool>();
	}

	const auto pixelSize= result.find("pixel_size");
	if (pixelSize != result.end() && pixelSize->is_object())
	{
		readInt(*pixelSize, "x", properties.pixelWidth);
		readInt(*pixelSize, "y", properties.pixelHeight);
	}

	outProperties= properties;
	return true;
}
} // namespace mikantap::app
