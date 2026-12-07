#include "MikanRpcClient.h"

#include <utility>
#include <vector>

namespace mikantap::app
{
const char* describeRpcState(RpcState state)
{
	switch (state)
	{
	case RpcState::idle:
		return "not connected";
	case RpcState::waitingForEditor:
		return "waiting for the editor";
	case RpcState::initializing:
		return "introducing this client";
	case RpcState::findingCamera:
		return "finding the camera";
	case RpcState::readingCamera:
		return "reading the camera";
	case RpcState::waitingForPicture:
		return "waiting for a picture";
	case RpcState::allocating:
		return "allocating the color buffer";
	case RpcState::publishing:
		return "sending pictures";
	case RpcState::resizing:
		return "resizing the color buffer";
	case RpcState::shuttingDown:
		return "shutting down";
	case RpcState::closed:
		return "closed";
	case RpcState::failed:
		return "failed";
	}

	return "unknown";
}

MikanRpcClient::MikanRpcClient(SendFunction send, RpcClientInfo clientInfo)
	: m_send(std::move(send))
	, m_clientInfo(std::move(clientInfo))
{
}

void MikanRpcClient::handleLinkConnected()
{
	if (m_status.state == RpcState::idle)
	{
		m_status.state= RpcState::waitingForEditor;
	}
}

void MikanRpcClient::handleLinkEnded()
{
	// The editor tears the client down itself when its link ends, so there is
	// nothing left to free or dispose, and nothing more will be answered.
	m_pendingRequests.clear();
	m_hasSentInit= false;
	m_hasSentAllocate= false;
	m_status.allocatedWidth= 0;
	m_status.allocatedHeight= 0;

	if (m_status.state != RpcState::failed)
	{
		m_status.state= RpcState::closed;
	}
}

void MikanRpcClient::handleMessage(const std::string& message)
{
	const RpcFrame frame= parseRpcFrame(message);

	if (frame.kind == RpcFrameKind::event)
	{
		handleEvent(frame);
		return;
	}

	if (frame.kind != RpcFrameKind::result && frame.kind != RpcFrameKind::error)
	{
		return;
	}

	if (!frame.hasId)
	{
		// An error with no id: the editor could not read a message at all.
		if (frame.kind == RpcFrameKind::error && m_status.state != RpcState::shuttingDown)
		{
			fail("", frame.resultCode, "the editor could not read a message: " + frame.errorMessage);
		}

		return;
	}

	const auto pending= m_pendingRequests.find(frame.id);
	if (pending == m_pendingRequests.end())
	{
		return;
	}

	const std::string method= pending->second;
	m_pendingRequests.erase(pending);

	if (m_status.state == RpcState::shuttingDown)
	{
		// Whatever the answers say, the client is on its way out.
		if (m_pendingRequests.empty())
		{
			m_status.state= RpcState::closed;
		}

		return;
	}

	if (m_status.state == RpcState::failed || m_status.state == RpcState::closed)
	{
		return;
	}

	if (frame.kind == RpcFrameKind::result)
	{
		handleResult(method, frame);
	}
	else
	{
		handleError(method, frame);
	}
}

void MikanRpcClient::setPictureSize(int width, int height)
{
	if (width <= 0 || height <= 0 || (width == m_pictureWidth && height == m_pictureHeight))
	{
		return;
	}

	m_pictureWidth= width;
	m_pictureHeight= height;

	if (m_status.state == RpcState::waitingForPicture)
	{
		sendAllocate();
	}
	else if (m_status.state == RpcState::publishing)
	{
		sendFree();
	}

	// In any other state the new size is taken up when the sequence gets to
	// the render target.
}

void MikanRpcClient::handlePictureSubmitted()
{
	if (m_status.state != RpcState::publishing || m_status.allocatedWidth != m_pictureWidth
		|| m_status.allocatedHeight != m_pictureHeight)
	{
		return;
	}

	const int64_t requestId= takeRequestId();

	if (!sendRequest(k_publishRenderTargetMethod, makePublishRenderTargetRequest(requestId, m_status.cameraId),
					 requestId))
	{
		fail(k_publishRenderTargetMethod, "", "the message could not be sent");
		return;
	}

	m_status.publishedPictures++;
}

void MikanRpcClient::shutdown()
{
	if (m_isShutdownRequested)
	{
		return;
	}

	m_isShutdownRequested= true;

	bool hasSentAny= false;

	// Sent one after the other without waiting: the editor answers a client's
	// requests in the order they arrive.
	if (m_hasSentAllocate && m_status.cameraId >= 0)
	{
		const int64_t requestId= takeRequestId();

		hasSentAny|=
			sendRequest(k_freeRenderTargetMethod, makeFreeRenderTargetRequest(requestId, m_status.cameraId), requestId);
		m_hasSentAllocate= false;
	}

	if (m_hasSentInit)
	{
		const int64_t requestId= takeRequestId();

		hasSentAny|=
			sendRequest(k_disposeClientMethod, makeDisposeClientRequest(requestId, m_clientInfo.clientId), requestId);
		m_hasSentInit= false;
	}

	// A failure stays on show for the person to read.
	if (m_status.state != RpcState::failed)
	{
		m_status.state= hasSentAny ? RpcState::shuttingDown : RpcState::closed;
	}
}

bool MikanRpcClient::isShutDown() const { return m_isShutdownRequested && m_pendingRequests.empty(); }

bool MikanRpcClient::sendRequest(const char* method, const std::string& message, int64_t requestId)
{
	if (!m_send || !m_send(message))
	{
		return false;
	}

	m_pendingRequests[requestId]= method;
	return true;
}

void MikanRpcClient::fail(const std::string& method, const std::string& resultCode, const std::string& text)
{
	m_status.state= RpcState::failed;
	m_status.failedMethod= method;
	m_status.failedResultCode= resultCode;
	m_status.failureText= text;
}

void MikanRpcClient::handleEvent(const RpcFrame& frame)
{
	// Every other event the editor sends its clients is of no use here.
	if (frame.method != k_connectedEventMethod || m_isShutdownRequested)
	{
		return;
	}

	// The event can come in ahead of the link's own word that it connected.
	if (m_status.state == RpcState::idle || m_status.state == RpcState::waitingForEditor)
	{
		sendInit();
	}
}

void MikanRpcClient::handleResult(const std::string& method, const RpcFrame& frame)
{
	if (method == k_initClientMethod && m_status.state == RpcState::initializing)
	{
		const int64_t requestId= takeRequestId();

		if (!sendRequest(k_getComponentListMethod, makeGetComponentListRequest(requestId), requestId))
		{
			fail(k_getComponentListMethod, "", "the message could not be sent");
			return;
		}

		m_status.state= RpcState::findingCamera;
	}
	else if (method == k_getComponentListMethod && m_status.state == RpcState::findingCamera)
	{
		std::vector<int> cameraIds;

		if (!readComponentIdList(frame.payloadJson, cameraIds))
		{
			fail(method, "", "the editor's camera list could not be read");
			return;
		}

		if (cameraIds.empty())
		{
			fail(method, "", "the editor's project has no camera");
			return;
		}

		m_status.cameraId= cameraIds.front();

		const int64_t requestId= takeRequestId();

		if (!sendRequest(k_getCameraPropertiesMethod, makeGetCameraPropertiesRequest(requestId, m_status.cameraId),
						 requestId))
		{
			fail(k_getCameraPropertiesMethod, "", "the message could not be sent");
			return;
		}

		m_status.state= RpcState::readingCamera;
	}
	else if (method == k_getCameraPropertiesMethod && m_status.state == RpcState::readingCamera)
	{
		CameraProperties properties;

		if (!readCameraProperties(frame.payloadJson, properties))
		{
			fail(method, "", "the editor's camera properties could not be read");
			return;
		}

		m_status.cameraId= properties.cameraId;
		m_status.editorPixelWidth= properties.pixelWidth;
		m_status.editorPixelHeight= properties.pixelHeight;
		m_status.isCompositorRunning= properties.isCompositorRunning;

		allocateWhenPictureKnown();
	}
	else if (method == k_allocateRenderTargetMethod && m_status.state == RpcState::allocating)
	{
		// The picture may have changed size while the editor was allocating.
		if (m_status.allocatedWidth != m_pictureWidth || m_status.allocatedHeight != m_pictureHeight)
		{
			sendFree();
		}
		else
		{
			m_status.state= RpcState::publishing;
		}
	}
	else if (method == k_freeRenderTargetMethod && m_status.state == RpcState::resizing)
	{
		sendAllocate();
	}

	// A publish answers with nothing to act on.
}

void MikanRpcClient::handleError(const std::string& method, const RpcFrame& frame)
{
	// A camera with no video source has no properties to give, and still takes
	// a client's render target under the id the component list gave.
	if (method == k_getCameraPropertiesMethod && m_status.state == RpcState::readingCamera
		&& frame.resultCode == k_noVideoSourceResult)
	{
		m_status.cameraHasNoVideoSource= true;
		allocateWhenPictureKnown();
		return;
	}

	std::string text= "the editor refused " + method;

	if (!frame.errorMessage.empty())
	{
		text+= ": " + frame.errorMessage;
	}

	fail(method, frame.resultCode, text);
}

void MikanRpcClient::allocateWhenPictureKnown()
{
	if (m_pictureWidth > 0 && m_pictureHeight > 0)
	{
		sendAllocate();
	}
	else
	{
		m_status.state= RpcState::waitingForPicture;
	}
}

void MikanRpcClient::sendInit()
{
	const int64_t requestId= takeRequestId();

	if (!sendRequest(k_initClientMethod, makeInitClientRequest(requestId, m_clientInfo), requestId))
	{
		fail(k_initClientMethod, "", "the message could not be sent");
		return;
	}

	m_hasSentInit= true;
	m_status.state= RpcState::initializing;
}

void MikanRpcClient::sendAllocate()
{
	const int64_t requestId= takeRequestId();

	if (!sendRequest(k_allocateRenderTargetMethod,
					 makeAllocateRenderTargetRequest(requestId, m_status.cameraId, m_pictureWidth, m_pictureHeight),
					 requestId))
	{
		fail(k_allocateRenderTargetMethod, "", "the message could not be sent");
		return;
	}

	// Taken as the allocated size from here on: a later answer that it failed
	// stops the sequence anyway.
	m_hasSentAllocate= true;
	m_status.allocatedWidth= m_pictureWidth;
	m_status.allocatedHeight= m_pictureHeight;
	m_status.state= RpcState::allocating;
}

void MikanRpcClient::sendFree()
{
	const int64_t requestId= takeRequestId();

	if (!sendRequest(k_freeRenderTargetMethod, makeFreeRenderTargetRequest(requestId, m_status.cameraId), requestId))
	{
		fail(k_freeRenderTargetMethod, "", "the message could not be sent");
		return;
	}

	m_hasSentAllocate= false;
	m_status.allocatedWidth= 0;
	m_status.allocatedHeight= 0;
	m_status.state= RpcState::resizing;
}
} // namespace mikantap::app
