#pragma once

#include <optional>

namespace drp
{

/// @throw qwr::QwrException
/// @throw exception_aborted
std::optional<qwr::u8string> UploadArt( const metadb_handle_ptr& handle );

/// @throw exception_aborted
bool VerifyArtUrl( const qwr::u8string& url, abort_callback& aborter );

} // namespace drp
