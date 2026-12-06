#pragma once

#include "TapLink.h"

#include <memory>
#include <string>

// The links' factories with the protocol version left open, so a test can make
// an end that speaks another version. Everything else uses TapLink.h.

namespace mikantap::detail
{
std::unique_ptr<SenderLink> createSenderLink(std::unique_ptr<ISignaling> signaling, const std::string& lobbyCode,
											 const LinkSettings& settings, SenderLink::Callbacks callbacks,
											 uint32_t protocolVersion);

std::unique_ptr<ReceiverLink> createReceiverLink(std::unique_ptr<ISignaling> signaling, const LinkSettings& settings,
												 ReceiverLink::Callbacks callbacks, const ReceiverTestHooks* testHooks,
												 uint32_t protocolVersion);
} // namespace mikantap::detail
