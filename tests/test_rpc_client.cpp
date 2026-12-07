#include "Check.h"
#include "MikanRpcClient.h"

#include <string>
#include <vector>

// The app's sequence with the editor, driven with the answers an editor gives.

using namespace mikantap::app;

namespace
{
const char* const k_connectedEvent=
	R"({"jsonrpc":"2.0","method":"MikanConnectedEvent","params":{"serverVersion":{"version":1},)"
	R"("minClientVersion":{"version":1},"isClientCompatible":true,"httpPort":8081}})";

// Stands in for the link and the editor: keeps what the client sends, and
// answers it.
struct FakeEditor
{
	std::vector<std::string> sent;
	bool isLinkUp= true;

	MikanRpcClient::SendFunction makeSendFunction()
	{
		return [this](const std::string& message)
		{
			if (!isLinkUp)
			{
				return false;
			}

			sent.push_back(message);
			return true;
		};
	}

	size_t count() const { return sent.size(); }
	const std::string& last() const { return sent.back(); }
};

// The method a request names
std::string methodOf(const std::string& request)
{
	const std::string key= "\"method\":\"";
	const size_t start= request.find(key) + key.size();

	return request.substr(start, request.find('"', start) - start);
}

// The id a request carries, which comes last in each
std::string idOf(const std::string& request)
{
	const std::string key= ",\"id\":";
	const size_t start= request.rfind(key) + key.size();

	return request.substr(start, request.size() - 1 - start);
}

std::string makeResult(const std::string& request, const std::string& result)
{
	return R"({"jsonrpc":"2.0","id":)" + idOf(request) + R"(,"result":)" + result + "}";
}

std::string makeError(const std::string& request, const std::string& resultCode, int code)
{
	return R"({"jsonrpc":"2.0","id":)" + idOf(request) + R"(,"error":{"code":)" + std::to_string(code)
		   + R"(,"message":")" + resultCode + R"(","data":{"resultCode":")" + resultCode + R"("}}})";
}

std::string makeCameraProperties(int cameraId)
{
	return R"({"camera_id":)" + std::to_string(cameraId)
		   + R"(,"compositor_running":true,"camera_forward":{"x":0.0,"y":0.0,"z":-1.0},)"
			 R"("camera_up":{"x":0.0,"y":1.0,"z":0.0},"camera_position":{"x":0.0,"y":0.0,"z":0.0},)"
			 R"("pixel_size":{"x":1920,"y":1080},"aux_pixel_size":{"x":1920,"y":1080},)"
			 R"("focal_length":{"x":1400.0,"y":1400.0},"principal_point":{"x":960.0,"y":540.0},)"
			 R"("z_bounds":{"x":0.1,"y":100.0}})";
}

RpcClientInfo makeClientInfo()
{
	RpcClientInfo info;
	info.clientId= "MikanTap-Test";
	info.applicationName= "MikanTap";
	return info;
}

// Runs the sequence up to sending pictures, checking each request on the way.
// Camera 4 is the first of the two the editor lists.
void runToPublishing(FakeEditor& editor, MikanRpcClient& client)
{
	client.setPictureSize(1280, 720);
	client.handleLinkConnected();
	CHECK(client.getStatus().state == RpcState::waitingForEditor);
	CHECK(editor.count() == 0);

	client.handleMessage(k_connectedEvent);
	CHECK(client.getStatus().state == RpcState::initializing);
	CHECK(methodOf(editor.last()) == "InitClientRequest");
	CHECK(editor.last().find(R"("clientId":"MikanTap-Test")") != std::string::npos);

	client.handleMessage(makeResult(editor.last(), "{}"));
	CHECK(client.getStatus().state == RpcState::findingCamera);
	CHECK(methodOf(editor.last()) == "GetComponentListRequest");

	client.handleMessage(makeResult(editor.last(), R"({"componentIdList":[4,7]})"));
	CHECK(client.getStatus().state == RpcState::readingCamera);
	CHECK(methodOf(editor.last()) == "GetCameraProperties");
	CHECK(editor.last().find(R"("camera_id":4)") != std::string::npos);

	client.handleMessage(makeResult(editor.last(), makeCameraProperties(4)));
	CHECK(client.getStatus().state == RpcState::allocating);
	CHECK(client.getStatus().editorPixelWidth == 1920);
	CHECK(methodOf(editor.last()) == "AllocateCameraRenderTargetTextures");
	CHECK(editor.last().find(R"("camera_id":4)") != std::string::npos);
	CHECK(editor.last().find(R"("width":1280,"height":720)") != std::string::npos);

	// No picture is published before the render target is there.
	const size_t sentBeforeAllocated= editor.count();
	client.handlePictureSubmitted();
	CHECK(editor.count() == sentBeforeAllocated);

	client.handleMessage(makeResult(editor.last(), "{}"));
	CHECK(client.getStatus().state == RpcState::publishing);
	CHECK(client.getStatus().allocatedWidth == 1280 && client.getStatus().allocatedHeight == 720);
}

void testHappyPath()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	runToPublishing(editor, client);

	// One publish for each picture, every one free-running
	const size_t sentBefore= editor.count();

	for (int picture= 0; picture < 3; picture++)
	{
		client.handlePictureSubmitted();
		CHECK(methodOf(editor.last()) == "PublishCameraRenderTargetTextures");
		CHECK(editor.last().find(R"("camera_id":4,"frame_index":-1)") != std::string::npos);
	}

	CHECK(editor.count() == sentBefore + 3);
	CHECK(client.getStatus().publishedPictures == 3);

	// The answers change nothing, and an event of no use here is ignored.
	for (size_t index= sentBefore; index < editor.count(); index++)
	{
		client.handleMessage(makeResult(editor.sent[index], "{}"));
	}

	client.handleMessage(R"({"jsonrpc":"2.0","method":"MikanCameraNewFrameEvent","params":{"frame":1}})");
	client.handleMessage("not json");
	CHECK(client.getStatus().state == RpcState::publishing);
}

void testEventBeforeLink()
{
	// The editor's hello can come in before the link's own word that it is up.
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	client.handleMessage(k_connectedEvent);
	CHECK(client.getStatus().state == RpcState::initializing);

	client.handleLinkConnected();
	CHECK(client.getStatus().state == RpcState::initializing);
	CHECK(editor.count() == 1);
}

void testNoPictureYet()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	client.handleLinkConnected();
	client.handleMessage(k_connectedEvent);
	client.handleMessage(makeResult(editor.last(), "{}"));
	client.handleMessage(makeResult(editor.last(), R"({"componentIdList":[0]})"));
	client.handleMessage(makeResult(editor.last(), makeCameraProperties(0)));
	CHECK(client.getStatus().state == RpcState::waitingForPicture);

	client.setPictureSize(640, 360);
	CHECK(client.getStatus().state == RpcState::allocating);
	CHECK(editor.last().find(R"("width":640,"height":360)") != std::string::npos);
}

// An error answer at the step'th request stops the sequence there.
void testErrorAtStep(int step, const char* method, const char* resultCode)
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());
	const char* const results[]= {"{}", R"({"componentIdList":[2]})", nullptr, "{}"};

	client.setPictureSize(1280, 720);
	client.handleLinkConnected();
	client.handleMessage(k_connectedEvent);

	for (int index= 0; index < step; index++)
	{
		client.handleMessage(makeResult(editor.last(), results[index] ? results[index] : makeCameraProperties(2)));
	}

	if (step == 4)
	{
		client.handlePictureSubmitted();
	}

	CHECK(methodOf(editor.last()) == method);

	const size_t sentBefore= editor.count();
	client.handleMessage(makeError(editor.last(), resultCode, 100));

	const RpcStatus& status= client.getStatus();
	CHECK(status.state == RpcState::failed);
	CHECK(status.failedMethod == method);
	CHECK(status.failedResultCode == resultCode);
	CHECK(!status.failureText.empty());

	// Nothing more is sent, whatever comes.
	client.handlePictureSubmitted();
	client.setPictureSize(320, 240);
	CHECK(editor.count() == sentBefore);
}

void testErrors()
{
	testErrorAtStep(0, "InitClientRequest", "MalformedParameters");
	testErrorAtStep(1, "GetComponentListRequest", "MalformedParameters");
	// NoVideoSource at this step is not a failure: see testNoVideoSource.
	testErrorAtStep(2, "GetCameraProperties", "InvalidCameraID");
	testErrorAtStep(3, "AllocateCameraRenderTargetTextures", "GeneralError");
	testErrorAtStep(4, "PublishCameraRenderTargetTextures", "UnknownClient");
}

// A camera with no video source answers its properties with NoVideoSource,
// and the sequence goes on with the id the component list gave.
void testNoVideoSource(bool hasPicture)
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	if (hasPicture)
	{
		client.setPictureSize(1280, 720);
	}

	client.handleLinkConnected();
	client.handleMessage(k_connectedEvent);
	client.handleMessage(makeResult(editor.last(), "{}"));
	client.handleMessage(makeResult(editor.last(), R"({"componentIdList":[6,9]})"));
	CHECK(methodOf(editor.last()) == "GetCameraProperties");

	client.handleMessage(makeError(editor.last(), "NoVideoSource", 100));

	const RpcStatus& status= client.getStatus();
	CHECK(status.cameraHasNoVideoSource);
	CHECK(status.cameraId == 6);
	CHECK(status.failedMethod.empty());

	if (!hasPicture)
	{
		CHECK(status.state == RpcState::waitingForPicture);
		client.setPictureSize(1280, 720);
	}

	CHECK(client.getStatus().state == RpcState::allocating);
	CHECK(methodOf(editor.last()) == "AllocateCameraRenderTargetTextures");
	CHECK(editor.last().find(R"("camera_id":6)") != std::string::npos);
	CHECK(editor.last().find(R"("width":1280,"height":720)") != std::string::npos);

	client.handleMessage(makeResult(editor.last(), "{}"));
	CHECK(client.getStatus().state == RpcState::publishing);

	client.handlePictureSubmitted();
	CHECK(methodOf(editor.last()) == "PublishCameraRenderTargetTextures");
	CHECK(editor.last().find(R"("camera_id":6,"frame_index":-1)") != std::string::npos);
}

void testNoCamera()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	client.handleLinkConnected();
	client.handleMessage(k_connectedEvent);
	client.handleMessage(makeResult(editor.last(), "{}"));
	client.handleMessage(makeResult(editor.last(), R"({"componentIdList":[]})"));

	CHECK(client.getStatus().state == RpcState::failed);
	CHECK(client.getStatus().failedMethod == "GetComponentListRequest");
	CHECK(client.getStatus().failedResultCode.empty());
}

void testUnreadableMessage()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	client.handleLinkConnected();
	client.handleMessage(k_connectedEvent);
	client.handleMessage(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"MalformedParameters",)"
						 R"("data":{"resultCode":"MalformedParameters"}}})");

	CHECK(client.getStatus().state == RpcState::failed);
	CHECK(client.getStatus().failedResultCode == "MalformedParameters");
}

void testSendFails()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	editor.isLinkUp= false;
	client.handleLinkConnected();
	client.handleMessage(k_connectedEvent);

	CHECK(client.getStatus().state == RpcState::failed);
	CHECK(client.getStatus().failedMethod == "InitClientRequest");
}

void testSizeChange()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	runToPublishing(editor, client);

	// A new size frees the render target first, and publishes nothing until
	// it is allocated again.
	client.setPictureSize(640, 480);
	CHECK(client.getStatus().state == RpcState::resizing);
	CHECK(methodOf(editor.last()) == "FreeCameraRenderTargetTextures");
	CHECK(editor.last().find(R"("camera_id":4)") != std::string::npos);

	const size_t sentWhileFreeing= editor.count();
	client.handlePictureSubmitted();
	CHECK(editor.count() == sentWhileFreeing);

	client.handleMessage(makeResult(editor.last(), "{}"));
	CHECK(client.getStatus().state == RpcState::allocating);
	CHECK(methodOf(editor.last()) == "AllocateCameraRenderTargetTextures");
	CHECK(editor.last().find(R"("width":640,"height":480)") != std::string::npos);

	// Another change while that allocation is under way is taken up when it
	// is answered.
	const std::string allocateRequest= editor.last();
	client.setPictureSize(800, 600);
	CHECK(editor.last() == allocateRequest);

	client.handleMessage(makeResult(allocateRequest, "{}"));
	CHECK(client.getStatus().state == RpcState::resizing);
	CHECK(methodOf(editor.last()) == "FreeCameraRenderTargetTextures");

	client.handleMessage(makeResult(editor.last(), "{}"));
	CHECK(editor.last().find(R"("width":800,"height":600)") != std::string::npos);

	client.handleMessage(makeResult(editor.last(), "{}"));
	CHECK(client.getStatus().state == RpcState::publishing);
	CHECK(client.getStatus().allocatedWidth == 800 && client.getStatus().allocatedHeight == 600);

	client.handlePictureSubmitted();
	CHECK(methodOf(editor.last()) == "PublishCameraRenderTargetTextures");
}

void testShutdown()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	runToPublishing(editor, client);
	client.handlePictureSubmitted();
	const std::string unansweredPublish= editor.last();

	// Free, then dispose, sent together
	const size_t sentBefore= editor.count();
	client.shutdown();

	CHECK(editor.count() == sentBefore + 2);
	CHECK(methodOf(editor.sent[sentBefore]) == "FreeCameraRenderTargetTextures");
	CHECK(editor.sent[sentBefore].find(R"("camera_id":4)") != std::string::npos);
	CHECK(methodOf(editor.sent[sentBefore + 1]) == "DisposeClientRequest");
	CHECK(editor.sent[sentBefore + 1].find(R"("clientId":"MikanTap-Test")") != std::string::npos);
	CHECK(client.getStatus().state == RpcState::shuttingDown);
	CHECK(!client.isShutDown());

	// Nothing is published once shutting down.
	client.handlePictureSubmitted();
	CHECK(editor.count() == sentBefore + 2);

	// Done once everything sent is answered, errors included
	client.handleMessage(makeResult(unansweredPublish, "{}"));
	client.handleMessage(makeResult(editor.sent[sentBefore], "{}"));
	CHECK(!client.isShutDown());
	client.handleMessage(makeError(editor.sent[sentBefore + 1], "UnknownClient", 13));
	CHECK(client.isShutDown());
	CHECK(client.getStatus().state == RpcState::closed);
}

void testShutdownBeforeInit()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	client.handleLinkConnected();
	client.shutdown();

	CHECK(editor.count() == 0);
	CHECK(client.isShutDown());
	CHECK(client.getStatus().state == RpcState::closed);

	// The editor's hello after that starts nothing.
	client.handleMessage(k_connectedEvent);
	CHECK(editor.count() == 0);
}

void testShutdownAfterFailure()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	client.handleLinkConnected();
	client.handleMessage(k_connectedEvent);
	client.handleMessage(makeResult(editor.last(), "{}"));
	client.handleMessage(makeError(editor.last(), "MalformedParameters", -32602));
	CHECK(client.getStatus().state == RpcState::failed);

	// The client was introduced, so it is disposed, and the failure stays on show.
	client.shutdown();
	CHECK(methodOf(editor.last()) == "DisposeClientRequest");
	CHECK(client.getStatus().state == RpcState::failed);
	CHECK(!client.isShutDown());

	client.handleMessage(makeResult(editor.last(), "{}"));
	CHECK(client.isShutDown());
	CHECK(client.getStatus().failedMethod == "GetComponentListRequest");
}

void testLinkEnded()
{
	FakeEditor editor;
	MikanRpcClient client(editor.makeSendFunction(), makeClientInfo());

	runToPublishing(editor, client);
	client.handleLinkEnded();
	CHECK(client.getStatus().state == RpcState::closed);

	// The editor dropped the client with the link, so there is nothing to undo.
	const size_t sentBefore= editor.count();
	client.shutdown();
	CHECK(editor.count() == sentBefore);
	CHECK(client.isShutDown());
}
} // namespace

int main()
{
	testHappyPath();
	testEventBeforeLink();
	testNoPictureYet();
	testErrors();
	testNoVideoSource(true);
	testNoVideoSource(false);
	testNoCamera();
	testUnreadableMessage();
	testSendFails();
	testSizeChange();
	testShutdown();
	testShutdownBeforeInit();
	testShutdownAfterFailure();
	testLinkEnded();

	return finishTests("test_rpc_client");
}
