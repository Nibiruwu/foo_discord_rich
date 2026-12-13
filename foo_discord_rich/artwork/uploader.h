#pragma once

#include <optional>

namespace drp
{

enum class UrlVerifyStatus
{
    Valid,
    Dead,
    TransientError,
};

/// @throw qwr::QwrException
/// @throw exception_aborted
std::optional<qwr::u8string> UploadArt( const metadb_handle_ptr& handle, abort_callback& aborter );

/// @throw exception_aborted
UrlVerifyStatus VerifyArtUrl( const qwr::u8string& url, abort_callback& aborter );

} // namespace drp
