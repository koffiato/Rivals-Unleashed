// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs online/networking fixes and dead-server startup popup bypass:
// - ClientPresenceEntity startup Blaze sign-in bypass and Winsock redirector
// - Blaze::Xml2Decoder nesting/EOF guards and QosApi fixes
// - EA::Json::JsonDomReader leak fix
// - OriginRichPresenceManager cooldown fix and DIME queue/reconnect fixes
void InstallOnlineNetworkFixes();

} // namespace ru::gameplay
