#pragma once

#include "MikanRpcMessages.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>

// The conversation with the editor that makes MikanTap a client there with a
// color buffer, as a state machine over the messages in MikanRpcMessages.h.
//
// It is handed a function that sends a message, and is fed the editor's
// messages and the size of the pictures being sent. It knows nothing of the
// link or the pictures themselves, so a test drives it with strings.
//
// The sequence, once the editor has sent MikanConnectedEvent:
// 1. InitClientRequest
// 2. GetComponentListRequest, taking the first camera in the list
// 3. GetCameraProperties for that camera. A camera with no video source
//    answers NoVideoSource, and the sequence goes on with the listed id.
// 4. AllocateCameraRenderTargetTextures, color only, at the picture's size
// 5. PublishCameraRenderTargetTextures for every picture sent
// A picture of a new size frees the render target and allocates it again.
// shutdown() frees it and disposes the client. Any error answer stops the
// sequence in the failed state.
//
// Not thread safe: one thread makes every call.

namespace mikantap::app
{
enum class RpcState
{
	// The link is not connected yet
	idle,
	// Connected, waiting for the editor's MikanConnectedEvent
	waitingForEditor,
	initializing,
	findingCamera,
	readingCamera,
	// The camera is known and no picture has given a size yet
	waitingForPicture,
	allocating,
	// The render target is allocated: each picture is published
	publishing,
	// Freeing the render target to allocate it at a new size
	resizing,
	// shutdown() sent its requests and waits for their answers
	shuttingDown,
	// Done: shut down, or the link ended
	closed,
	// An error answer stopped the sequence. RpcStatus says which.
	failed,
};

const char* describeRpcState(RpcState state);

struct RpcStatus
{
	RpcState state= RpcState::idle;
	int cameraId= -1;
	// The size the editor's camera asks for, and the size allocated
	int editorPixelWidth= 0;
	int editorPixelHeight= 0;
	bool isCompositorRunning= false;
	// The editor answered GetCameraProperties with NoVideoSource. The sequence
	// goes on without the camera's properties.
	bool cameraHasNoVideoSource= false;
	int allocatedWidth= 0;
	int allocatedHeight= 0;
	uint64_t publishedPictures= 0;
	// Why the sequence failed: the request, the editor's result name (empty
	// when the failure is not an error answer), and a sentence for a person
	std::string failedMethod;
	std::string failedResultCode;
	std::string failureText;
};

class MikanRpcClient
{
public:
	// Sends one message to the editor. False when it could not be sent.
	using SendFunction= std::function<bool(const std::string& message)>;

	MikanRpcClient(SendFunction send, RpcClientInfo clientInfo);

	// The link is connected. The sequence starts when the editor says hello.
	void handleLinkConnected();
	// The link is gone, and with it the editor's side of the conversation
	void handleLinkEnded();
	// One message from the editor
	void handleMessage(const std::string& message);

	// The size of the pictures now being sent. Zero is ignored.
	void setPictureSize(int width, int height);
	// A picture was sent. Publishes it once a render target of its size is
	// allocated.
	void handlePictureSubmitted();

	// Frees the render target and disposes the client, as far as either was
	// set up. isShutDown() turns true when the editor has answered.
	void shutdown();
	bool isShutDown() const;

	const RpcStatus& getStatus() const { return m_status; }

private:
	bool sendRequest(const char* method, const std::string& message, int64_t requestId);
	int64_t takeRequestId() { return m_nextRequestId++; }
	void fail(const std::string& method, const std::string& resultCode, const std::string& text);

	void handleEvent(const RpcFrame& frame);
	void handleResult(const std::string& method, const RpcFrame& frame);
	void handleError(const std::string& method, const RpcFrame& frame);

	// Allocates the render target, or waits for a picture to give its size
	void allocateWhenPictureKnown();
	void sendInit();
	void sendAllocate();
	void sendFree();

	SendFunction m_send;
	RpcClientInfo m_clientInfo;
	RpcStatus m_status;
	int64_t m_nextRequestId= 1;
	// The method of every request the editor has not answered yet, by id
	std::map<int64_t, std::string> m_pendingRequests;

	int m_pictureWidth= 0;
	int m_pictureHeight= 0;
	// What the editor may be holding for this client, so shutdown undoes it
	bool m_hasSentInit= false;
	bool m_hasSentAllocate= false;
	bool m_isShutdownRequested= false;
};
} // namespace mikantap::app
