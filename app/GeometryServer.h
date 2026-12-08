#pragma once

#include <functional>
#include <memory>
#include <string>

// The editor's HTTP port, as far as a client on this machine needs it: a
// client fetches a model stencil's mesh from /geometry/ there. This serves
// those paths on a port of this machine by asking the editor for each file
// over the link, where it crosses in parts as control messages.

namespace mikantap::app
{
class GeometryServer
{
public:
	// Sends the editor one control message. False when there is no link.
	using SendToEditor= std::function<bool(const std::string& message)>;

	// Listens at once, on a port the system picks
	explicit GeometryServer(SendToEditor sendToEditor);
	~GeometryServer();

	GeometryServer(const GeometryServer&)= delete;
	GeometryServer& operator=(const GeometryServer&)= delete;

	// 0 when no port could be opened
	int getPort() const;

	// A control message from the editor: a part of a file, or its refusal
	void onControlMessage(const std::string& message);

	// The link went down, so no file that is waited for will arrive
	void failPending();

private:
	class Impl;
	std::unique_ptr<Impl> m_impl;
};
} // namespace mikantap::app
