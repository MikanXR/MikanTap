#include "Check.h"
#include "MikanRpcMessages.h"

#include <string>
#include <vector>

// The app's JSON-RPC messages to the editor, against the exact text each must
// be. These strings are the contract with the editor's request readers, which
// fail a request that leaves out a field of its struct, names one wrongly, or
// spells an enum value another way. A MikanXR test feeds the same strings to
// the editor's own readers.

using namespace mikantap::app;

namespace
{
RpcClientInfo makeClientInfo()
{
	RpcClientInfo info;

	info.clientId= "MikanTap-Studio";
	info.engineName= "Spout2";
	info.engineVersion= "2.007h";
	info.applicationName= "MikanTap";
	info.applicationVersion= "1";

	return info;
}

void testRequests()
{
	CHECK(makeInitClientRequest(1, makeClientInfo())
		  == R"({"jsonrpc":"2.0","method":"InitClientRequest","params":{"clientInfo":{"clientId":"MikanTap-Studio",)"
			 R"("engineName":"Spout2","engineVersion":"2.007h","applicationName":"MikanTap","applicationVersion":"1",)"
			 R"("xrDeviceName":"","graphicsAPI":"UNKNOWN","supportsRGB24":false,"supportsRGBA32":true,)"
			 R"("supportsBGRA32":false,"supportsDepth":false}},"id":1})");

	CHECK(makeGetComponentListRequest(2)
		  == R"({"jsonrpc":"2.0","method":"GetComponentListRequest","params":{"ownerSystem":"CameraObjectSystem",)"
			 R"("componentClassName":"CameraComponent"},"id":2})");

	CHECK(makeGetCameraPropertiesRequest(3, 0)
		  == R"({"jsonrpc":"2.0","method":"GetCameraProperties","params":{"camera_id":0},"id":3})");

	CHECK(makeAllocateRenderTargetRequest(4, 0, 1280, 720)
		  == R"({"jsonrpc":"2.0","method":"AllocateCameraRenderTargetTextures","params":{"camera_id":0,)"
			 R"("descriptor":{"color_buffer_type":"RGBA32","depth_buffer_type":"NODEPTH",)"
			 R"("shadow_buffer_type":"NOSHADOW","width":1280,"height":720,"aux_width":0,"aux_height":0,)"
			 R"("graphicsAPI":"UNKNOWN"}},"id":4})");

	CHECK(makePublishRenderTargetRequest(5, 0)
		  == R"({"jsonrpc":"2.0","method":"PublishCameraRenderTargetTextures","params":{"camera_id":0,)"
			 R"("frame_index":-1},"id":5})");

	CHECK(makeFreeRenderTargetRequest(6, 0)
		  == R"({"jsonrpc":"2.0","method":"FreeCameraRenderTargetTextures","params":{"camera_id":0},"id":6})");

	CHECK(makeDisposeClientRequest(7, "MikanTap-Studio")
		  == R"({"jsonrpc":"2.0","method":"DisposeClientRequest","params":{"clientId":"MikanTap-Studio"},"id":7})");
}

void testEscaping()
{
	// A name with a quote and a non-ASCII letter stays one valid JSON string.
	RpcClientInfo info= makeClientInfo();
	info.clientId= "MikanTap-\"Bj\xC3\xB6rk\"";

	const std::string request= makeDisposeClientRequest(8, info.clientId);

	CHECK(request
		  == "{\"jsonrpc\":\"2.0\",\"method\":\"DisposeClientRequest\",\"params\":{\"clientId\":"
			 "\"MikanTap-\\\"Bj\xC3\xB6rk\\\"\"},\"id\":8}");
}

void testResults()
{
	const RpcFrame list= parseRpcFrame(R"({"jsonrpc":"2.0","id":2,"result":{"componentIdList":[3,5]}})");

	CHECK(list.kind == RpcFrameKind::result);
	CHECK(list.hasId && list.id == 2);

	std::vector<int> ids;
	CHECK(readComponentIdList(list.payloadJson, ids));
	CHECK(ids.size() == 2 && ids[0] == 3 && ids[1] == 5);

	// A project with no camera answers an empty list.
	CHECK(readComponentIdList(R"({"componentIdList":[]})", ids));
	CHECK(ids.empty());
	CHECK(!readComponentIdList(R"({})", ids));
	CHECK(!readComponentIdList(R"({"componentIdList":["3"]})", ids));

	// A request answered with the plain MikanResponse has an empty result.
	const RpcFrame empty= parseRpcFrame(R"({"jsonrpc":"2.0","id":1,"result":{}})");
	CHECK(empty.kind == RpcFrameKind::result);
	CHECK(empty.id == 1);
	CHECK(empty.payloadJson == "{}");

	const RpcFrame properties=
		parseRpcFrame(R"({"jsonrpc":"2.0","id":3,"result":{"camera_id":0,"compositor_running":true,)"
					  R"("camera_forward":{"x":0.0,"y":0.0,"z":-1.0},"camera_up":{"x":0.0,"y":1.0,"z":0.0},)"
					  R"("camera_position":{"x":0.0,"y":1.5,"z":2.0},"pixel_size":{"x":1920,"y":1080},)"
					  R"("aux_pixel_size":{"x":1920,"y":1080},"focal_length":{"x":1400.0,"y":1400.0},)"
					  R"("principal_point":{"x":960.0,"y":540.0},"z_bounds":{"x":0.1,"y":100.0}}})");

	CHECK(properties.kind == RpcFrameKind::result);

	CameraProperties camera;
	CHECK(readCameraProperties(properties.payloadJson, camera));
	CHECK(camera.cameraId == 0);
	CHECK(camera.pixelWidth == 1920 && camera.pixelHeight == 1080);
	CHECK(camera.isCompositorRunning);

	CHECK(!readCameraProperties(R"({"compositor_running":true})", camera));
}

void testErrors()
{
	const RpcFrame error= parseRpcFrame(R"({"jsonrpc":"2.0","id":3,"error":{"code":105,"message":"InvalidCameraID",)"
										R"("data":{"resultCode":"InvalidCameraID"}}})");

	CHECK(error.kind == RpcFrameKind::error);
	CHECK(error.hasId && error.id == 3);
	CHECK(error.errorCode == 105);
	CHECK(error.errorMessage == "InvalidCameraID");
	CHECK(error.resultCode == "InvalidCameraID");

	// A refused method is answered as an unknown one.
	const RpcFrame refused=
		parseRpcFrame(R"({"jsonrpc":"2.0","id":9,"error":{"code":-32601,"message":"UnknownFunction",)"
					  R"("data":{"resultCode":"UnknownFunction"}}})");

	CHECK(refused.kind == RpcFrameKind::error);
	CHECK(refused.errorCode == -32601);
	CHECK(refused.resultCode == "UnknownFunction");

	// A message the editor could not parse is answered with a null id.
	const RpcFrame unparsed=
		parseRpcFrame(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"MalformedParameters",)"
					  R"("data":{"resultCode":"MalformedParameters"}}})");

	CHECK(unparsed.kind == RpcFrameKind::error);
	CHECK(!unparsed.hasId);
	CHECK(unparsed.resultCode == "MalformedParameters");
}

void testEvents()
{
	const RpcFrame connected=
		parseRpcFrame(R"({"jsonrpc":"2.0","method":"MikanConnectedEvent","params":{"serverVersion":{"version":1},)"
					  R"("minClientVersion":{"version":1},"isClientCompatible":true,"httpPort":8081}})");

	CHECK(connected.kind == RpcFrameKind::event);
	CHECK(connected.method == "MikanConnectedEvent");
	CHECK(!connected.hasId);
	CHECK(connected.payloadJson.find("\"httpPort\":8081") != std::string::npos);

	const RpcFrame frameEvent=
		parseRpcFrame(R"({"jsonrpc":"2.0","method":"MikanCameraNewFrameEvent","params":{"frame":12}})");

	CHECK(frameEvent.kind == RpcFrameKind::event);
	CHECK(frameEvent.method == "MikanCameraNewFrameEvent");
}

void testInvalid()
{
	CHECK(parseRpcFrame("not json").kind == RpcFrameKind::invalid);
	CHECK(parseRpcFrame("[1,2]").kind == RpcFrameKind::invalid);
	CHECK(parseRpcFrame(R"({"jsonrpc":"2.0"})").kind == RpcFrameKind::invalid);
	// A request from the editor is nothing a client answers.
	CHECK(parseRpcFrame(R"({"jsonrpc":"2.0","method":"Ping","params":{},"id":4})").kind == RpcFrameKind::invalid);
}
} // namespace

int main()
{
	testRequests();
	testEscaping();
	testResults();
	testErrors();
	testEvents();
	testInvalid();

	return finishTests("test_rpc_messages");
}
