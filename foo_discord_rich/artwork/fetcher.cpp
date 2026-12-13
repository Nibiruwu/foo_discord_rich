#include <stdafx.h>

#include "fetcher.h"

#include <artwork/musicbrainz_fetcher.h>
#include <artwork/uploader.h>
#include <discord/discord_integration.h>

#include <component_paths.h>

#include <cpr/cpr.h>
#include <qwr/abort_callback.h>
#include <qwr/algorithm.h>
#include <qwr/file_helpers.h>
#include <qwr/thread_name_setter.h>
#include <qwr/visitor.h>

namespace fs = std::filesystem;

namespace
{

const std::chrono::seconds kRequestProcessingDelay{ 1 };
const std::chrono::seconds kFailedUploadRetryCooldown{ 30 };

}

namespace
{

qwr::u8string GenerateMusicBrainzArtPinId( const qwr::u8string& artist, const qwr::u8string& album )
{
    return artist + "|" + album;
}

std::optional<qwr::u8string> GenerateArtPinId( const drp::ArtworkFetcher::FetchRequest& request )
{
    const auto artPinId = std::visit(
        qwr::Visitor{
            []( const drp::ArtworkFetcher::MusicBrainzFetchRequest& req ) {
                const auto& [artist, album, userReleaseMbidOpt] = req;
                if ( artist.empty() || album.empty() )
                {
                    return qwr::u8string{};
                }
                return GenerateMusicBrainzArtPinId( req.artist, req.album );
            },
            []( const drp::ArtworkFetcher::UploadRequest& req ) {
                return req.artPinId;
            } },
        request );
    return ( artPinId.empty() ? std::optional<qwr::u8string>{} : artPinId );
}

bool IsTemporaryArtUrl( qwr::u8string_view url )
{
    return url.find( "litter.catbox.moe" ) != qwr::u8string_view::npos
           || url.find( "litterbox.catbox.moe" ) != qwr::u8string_view::npos;
}

bool IsRequestExecutable( const drp::ArtworkFetcher::FetchRequest& /*request*/ )
{
    return true;
}

} // namespace

namespace drp
{

drp::ArtworkFetcher& ArtworkFetcher::Get()
{
    static ArtworkFetcher instance;
    return instance;
}

void ArtworkFetcher::Initialize()
{
    LoadCache();
    StartThread();
}

void ArtworkFetcher::Finalize()
{
    StopThread();
    SaveCache();
}

std::optional<qwr::u8string> ArtworkFetcher::GetArtUrl( const FetchRequest& request )
{
    const auto artPinIdOpt = GenerateArtPinId( request );
    if ( !artPinIdOpt )
    {
        return std::nullopt;
    }

    if ( !IsRequestExecutable( request ) )
    {
        return std::nullopt;
    }

    {
        std::unique_lock lock( mutex_ );

        if ( const auto artUrlOpt = qwr::FindOrDefault( artPinIdToArtUrl_, *artPinIdOpt, std::nullopt );
             artUrlOpt )
        {
            if ( !verifiedArtUrls_.contains( *artUrlOpt ) )
            {
                if ( currentRequestOpt_ != request )
                {
                    if ( activeRequestAborter_ )
                    {
                        activeRequestAborter_->abort();
                    }
                    currentRequestOpt_ = request;
                    lock.unlock();
                    cv_.notify_all();
                }
            }
            return artUrlOpt;
        }

        if ( const auto cooldownIt = failedUploadCooldowns_.find( *artPinIdOpt );
             cooldownIt != failedUploadCooldowns_.end() && std::chrono::steady_clock::now() < cooldownIt->second )
        {
            return std::nullopt;
        }

        if ( currentRequestOpt_ != request )
        {
            if ( activeRequestAborter_ )
            {
                activeRequestAborter_->abort();
            }
            currentRequestOpt_ = request;
            lock.unlock();
            cv_.notify_all();
        }
    }

    return std::nullopt;
}

void ArtworkFetcher::LoadCache( bool throwOnError )
{
    using json = nlohmann::json;

    try
    {
        const auto cachePath = GetCacheFilePath();
        if ( !fs::exists( cachePath ) )
        {
            return;
        }

        const auto content = qwr::file::ReadFile( cachePath, CP_UTF8 );
        std::unordered_map<qwr::u8string, std::optional<qwr::u8string>> loadedCache;
        json::parse( content ).get_to( loadedCache );
        const auto removedCount = std::erase_if( loadedCache, []( const auto& item ) {
            return !item.second.has_value() || item.second->empty() || IsTemporaryArtUrl( *item.second );
        } );

        {
            std::unique_lock lock( mutex_ );
            artPinIdToArtUrl_ = std::move( loadedCache );
            verifiedArtUrls_.clear();
            failedUploadCooldowns_.clear();
        }
        if ( removedCount > 0 )
        {
            SaveCache();
        }
    }
    catch ( const qwr::QwrException& e )
    {
        LogError( fmt::format( "Failed to load cache: {}", e.what() ) );
        if ( throwOnError )
        {
            throw;
        }
    }
    catch ( const json::exception& e )
    {
        LogError( fmt::format( "Failed to load cache: {}", e.what() ) );
        if ( throwOnError )
        {
            throw;
        }
    }
    catch ( const fs::filesystem_error& e )
    {
        LogError( fmt::format( "Failed to load cache: {}", e.what() ) );
        if ( throwOnError )
        {
            throw;
        }
    }
}

void ArtworkFetcher::SaveCache()
{
    using json = nlohmann::json;

    try
    {
        const auto cachePath = GetCacheFilePath();
        fs::create_directories( cachePath.parent_path() );

        std::string content;
        {
            std::unique_lock lock( mutex_ );
            std::unordered_map<qwr::u8string, std::optional<qwr::u8string>> persistentCache;
            persistentCache.reserve( artPinIdToArtUrl_.size() );
            for ( const auto& [pinId, urlOpt]: artPinIdToArtUrl_ )
            {
                if ( urlOpt && IsTemporaryArtUrl( *urlOpt ) )
                {
                    continue;
                }
                persistentCache.emplace( pinId, urlOpt );
            }
            content = json( persistentCache ).dump( 2 );
        }
        qwr::file::WriteFile( cachePath, content, false );
    }
    catch ( const qwr::QwrException& e )
    {
        LogError( fmt::format( "Failed to save cache: {}", e.what() ) );
    }
    catch ( const json::exception& e )
    {
        LogError( fmt::format( "Failed to save cache: {}", e.what() ) );
    }
    catch ( const fs::filesystem_error& e )
    {
        LogError( fmt::format( "Failed to save cache: {}", e.what() ) );
    }
}

std::filesystem::path ArtworkFetcher::GetCacheFilePath()
{
    static const auto cachePath = drp::path::ImageDir() / "art_urls.v2.1.2.json";
    return cachePath;
}

void ArtworkFetcher::StartThread()
{
    pThread_ = std::make_unique<std::jthread>( &ArtworkFetcher::ThreadMain, this );
    qwr::SetThreadName( *pThread_, "DRP ArtFetcher" );
}

void ArtworkFetcher::StopThread()
{
    if ( pThread_ )
    {
        {
            std::unique_lock lock( mutex_ );
            if ( activeRequestAborter_ )
            {
                activeRequestAborter_->abort();
            }
        }
        pThread_->request_stop();
        cv_.notify_all();
        pThread_.reset();
    }
}

void ArtworkFetcher::ThreadMain()
{
    auto token = pThread_->get_stop_token();
    std::optional<FetchRequest> lastRequest;

    while ( !token.stop_requested() )
    {
        try
        {
            std::optional<qwr::u8string> cachedUrlToVerify;
            std::shared_ptr<abort_callback_impl> reqAborter;
            {
                std::unique_lock lock( mutex_ );
                cv_.wait_for( lock, kRequestProcessingDelay, [&] {
                    return token.stop_requested() || lastRequest != currentRequestOpt_;
                } );

                if ( token.stop_requested() )
                {
                    return;
                }

                if ( currentRequestOpt_ )
                {
                    if ( const auto artPinIdOpt = GenerateArtPinId( *currentRequestOpt_ ); artPinIdOpt )
                    {
                        if ( const auto it = artPinIdToArtUrl_.find( *artPinIdOpt ); it != artPinIdToArtUrl_.end() )
                        {
                            if ( !it->second.has_value() || verifiedArtUrls_.contains( *it->second ) )
                            {
                                currentRequestOpt_.reset();
                                lastRequest.reset();
                                continue;
                            }
                        }
                    }
                }

                if ( lastRequest != currentRequestOpt_ )
                { // user requested new art, wait again
                    lastRequest = currentRequestOpt_;
                    continue;
                }

                if ( !lastRequest )
                {
                    continue;
                }

                if ( const auto artPinIdOpt = GenerateArtPinId( *lastRequest ); artPinIdOpt )
                {
                    if ( const auto it = artPinIdToArtUrl_.find( *artPinIdOpt );
                         it != artPinIdToArtUrl_.end() && it->second.has_value() && !verifiedArtUrls_.contains( *it->second ) )
                    {
                        cachedUrlToVerify = *it->second;
                    }
                }

                reqAborter = std::make_shared<abort_callback_impl>();
                activeRequestAborter_ = reqAborter;
            }

            const auto clearActiveAborter = [&]() {
                std::unique_lock lock( mutex_ );
                if ( activeRequestAborter_ == reqAborter )
                {
                    activeRequestAborter_.reset();
                }
            };

            const auto artPinIdOpt = GenerateArtPinId( *lastRequest );
            assert( artPinIdOpt );

            bool evictedDeadCache = false;
            if ( cachedUrlToVerify )
            {
                UrlVerifyStatus verifyStatus = UrlVerifyStatus::TransientError;
                try
                {
                    verifyStatus = VerifyArtUrl( *cachedUrlToVerify, *reqAborter );
                }
                catch ( const exception_aborted& /*e*/ )
                {
                    clearActiveAborter();
                    if ( qwr::GlobalAbortCallback::GetInstance().is_aborting() || token.stop_requested() )
                    {
                        return;
                    }
                    lastRequest.reset();
                    continue;
                }

                if ( verifyStatus == UrlVerifyStatus::Valid )
                {
                    std::unique_lock lock( mutex_ );
                    if ( activeRequestAborter_ == reqAborter )
                    {
                        activeRequestAborter_.reset();
                    }
                    verifiedArtUrls_.insert( *cachedUrlToVerify );
                    if ( lastRequest == currentRequestOpt_ )
                    {
                        currentRequestOpt_.reset();
                    }
                    lastRequest.reset();
                    continue;
                }

                if ( verifyStatus == UrlVerifyStatus::TransientError )
                { // Keep cached URL intact during transient network/DNS blips
                    std::unique_lock lock( mutex_ );
                    if ( activeRequestAborter_ == reqAborter )
                    {
                        activeRequestAborter_.reset();
                    }
                    if ( lastRequest == currentRequestOpt_ )
                    {
                        currentRequestOpt_.reset();
                    }
                    lastRequest.reset();
                    continue;
                }

                LogWarning( fmt::format( "Cached art URL is dead or empty (`{}`), re-fetching...", *cachedUrlToVerify ) );
                {
                    std::unique_lock lock( mutex_ );
                    artPinIdToArtUrl_.erase( *artPinIdOpt );
                }
                evictedDeadCache = true;
            }

            auto artUrlOpt = std::visit( [&]( const auto& arg ) { return ProcessFetchRequest( arg, *reqAborter ); }, *lastRequest );
            clearActiveAborter();

            if ( !artUrlOpt && ( qwr::GlobalAbortCallback::GetInstance().is_aborting() || token.stop_requested() ) )
            { // do not save nullopt if interrupted, because it might actually had the image
                return;
            }
            if ( !artUrlOpt && reqAborter->is_aborting() )
            { // cancelled because user switched to another track
                lastRequest.reset();
                continue;
            }

            if ( artUrlOpt && qwr::unicode::ToWide( *artUrlOpt ).length() > 254 )
            { // Discord API max image key size
                LogError( fmt::format( "Failed to process art url `{}`:\nlength is bigger than 254", *artUrlOpt ) );
                artUrlOpt.reset();
            }

            bool shouldSaveCache = evictedDeadCache;
            {
                std::unique_lock lock( mutex_ );

                const bool isUploadRequest = std::holds_alternative<UploadRequest>( *lastRequest );
                if ( artUrlOpt || !isUploadRequest )
                {
                    artPinIdToArtUrl_.insert_or_assign( *artPinIdOpt, artUrlOpt );
                    if ( artUrlOpt )
                    {
                        verifiedArtUrls_.insert( *artUrlOpt );
                        failedUploadCooldowns_.erase( *artPinIdOpt );
                        if ( !IsTemporaryArtUrl( *artUrlOpt ) )
                        {
                            shouldSaveCache = true;
                        }
                    }
                }
                else
                {
                    failedUploadCooldowns_.insert_or_assign(
                        *artPinIdOpt,
                        std::chrono::steady_clock::now() + kFailedUploadRetryCooldown );
                }

                if ( lastRequest == currentRequestOpt_ )
                {
                    currentRequestOpt_.reset();

                    if ( artUrlOpt || evictedDeadCache )
                    {
                        fb2k::inMainThread( [] {
                            auto pm = DiscordAdapter::GetInstance().GetPresenceModifier();
                            pm.UpdateImage();
                            auto pc = playback_control::get();
                            if ( pc->is_playing() )
                            {
                                pm.UpdateDuration( pc->playback_get_position() );
                            }
                        } );
                    }
                }
                lastRequest.reset();
            }
            if ( shouldSaveCache )
            {
                SaveCache();
            }
        }
        catch ( const std::exception& e )
        {
            LogError( fmt::format( "ArtFetcher thread error: {}", e.what() ) );
            lastRequest.reset();
        }
        catch ( ... )
        {
            LogError( "ArtFetcher thread error: unknown exception" );
            lastRequest.reset();
        }
    }
}

std::optional<qwr::u8string> ArtworkFetcher::ProcessFetchRequest( const MusicBrainzFetchRequest& request, abort_callback& /*aborter*/ )
{
    try
    {
        return musicbrainz::FetchArt( request.artist, request.album, request.userReleaseMbidOpt );
    }
    catch ( const qwr::QwrException& e )
    {
        LogError( e.what() );
        return std::nullopt;
    }
    catch ( const exception_aborted& /*e*/ )
    {
        return std::nullopt;
    }
    catch ( const std::exception& e )
    {
        LogError( e.what() );
        return std::nullopt;
    }
}

std::optional<qwr::u8string> ArtworkFetcher::ProcessFetchRequest( const UploadRequest& request, abort_callback& aborter )
{
    try
    {
        return UploadArt( request.handle, aborter );
    }
    catch ( const qwr::QwrException& e )
    {
        LogError( e.what() );
        return std::nullopt;
    }
    catch ( const exception_aborted& /*e*/ )
    {
        return std::nullopt;
    }
    catch ( const std::exception& e )
    {
        LogError( e.what() );
        return std::nullopt;
    }
}

} // namespace drp
