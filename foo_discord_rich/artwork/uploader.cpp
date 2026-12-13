#include <stdafx.h>

#include "uploader.h"

#include <component_paths.h>

#include <cpr/cpr.h>
#include <qwr/abort_callback.h>
#include <qwr/file_helpers.h>

#include <wincodec.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace
{

using namespace drp;

constexpr std::chrono::seconds kConnectTimeout{ 7 };
constexpr std::chrono::seconds kUploadTimeout{ 12 };
constexpr std::chrono::seconds kVerifyTimeout{ 7 };
constexpr size_t kMinImageBytes = 16;
constexpr UINT kCompressedArtSize = 750;
constexpr float kCompressedJpegQuality = 0.85f;

constexpr const char* kBrowserUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36";
constexpr const char* kAppUserAgent = DRP_UNDERSCORE_NAME "/" DRP_VERSION;

constexpr const char* kFreeimageUrl = "https://freeimage.host/api/1/upload";
constexpr const char* kFreeimagePublicKey = "6d207e02198a847aa98d0a2a901485a5";
constexpr const char* kCatboxUrl = "https://catbox.moe/user/api.php";
constexpr const char* kLitterboxUrl = "https://litterbox.catbox.moe/resources/internals/api.php";

struct ArtData
{
    album_art_data_ptr pArtData;
    std::optional<qwr::u8string> pathOpt;
};

struct ImageFormat
{
    qwr::u8string filename;
    qwr::u8string contentType;
};

std::mutex& GetHashCacheMutex()
{
    static std::mutex mutex;
    return mutex;
}

const fs::path& GetHashCachePath()
{
    static const fs::path cachePath = drp::path::ImageDir() / "upload_hash_cache.v2.json";
    return cachePath;
}

qwr::u8string TrimWhitespace( qwr::u8string_view input )
{
    const auto first = input.find_first_not_of( " \t\r\n" );
    if ( first == qwr::u8string_view::npos )
    {
        return {};
    }
    const auto last = input.find_last_not_of( " \t\r\n" );
    return qwr::u8string{ input.substr( first, last - first + 1 ) };
}

qwr::u8string ToLowerAscii( qwr::u8string_view input )
{
    qwr::u8string result;
    result.reserve( input.size() );
    for ( const unsigned char ch: input )
    {
        result.push_back( static_cast<char>( std::tolower( ch ) ) );
    }
    return result;
}

uint32_t Rotr32( uint32_t value, uint32_t bits )
{
    return ( value >> bits ) | ( value << ( 32u - bits ) );
}

qwr::u8string ComputeSha256Hex( const uint8_t* data, size_t size )
{
    static constexpr std::array<uint32_t, 64> kRoundConstants{
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };

    std::array<uint32_t, 8> state{
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };

    const auto processBlock = [&state]( const uint8_t* block ) {
        std::array<uint32_t, 64> w{};
        for ( size_t i = 0; i < 16; ++i )
        {
            w[i] = ( static_cast<uint32_t>( block[i * 4] ) << 24 )
                   | ( static_cast<uint32_t>( block[i * 4 + 1] ) << 16 )
                   | ( static_cast<uint32_t>( block[i * 4 + 2] ) << 8 )
                   | static_cast<uint32_t>( block[i * 4 + 3] );
        }
        for ( size_t i = 16; i < 64; ++i )
        {
            const uint32_t s0 = Rotr32( w[i - 15], 7 ) ^ Rotr32( w[i - 15], 18 ) ^ ( w[i - 15] >> 3 );
            const uint32_t s1 = Rotr32( w[i - 2], 17 ) ^ Rotr32( w[i - 2], 19 ) ^ ( w[i - 2] >> 10 );
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state[0];
        uint32_t b = state[1];
        uint32_t c = state[2];
        uint32_t d = state[3];
        uint32_t e = state[4];
        uint32_t f = state[5];
        uint32_t g = state[6];
        uint32_t h = state[7];

        for ( size_t i = 0; i < 64; ++i )
        {
            const uint32_t s1 = Rotr32( e, 6 ) ^ Rotr32( e, 11 ) ^ Rotr32( e, 25 );
            const uint32_t ch = ( e & f ) ^ ( ( ~e ) & g );
            const uint32_t temp1 = h + s1 + ch + kRoundConstants[i] + w[i];
            const uint32_t s0 = Rotr32( a, 2 ) ^ Rotr32( a, 13 ) ^ Rotr32( a, 22 );
            const uint32_t maj = ( a & b ) ^ ( a & c ) ^ ( b & c );
            const uint32_t temp2 = s0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    };

    size_t offset = 0;
    while ( offset + 64 <= size )
    {
        processBlock( data + offset );
        offset += 64;
    }

    std::array<uint8_t, 64> tail{};
    const size_t remaining = size - offset;
    if ( remaining > 0 )
    {
        std::copy_n( data + offset, remaining, tail.data() );
    }
    tail[remaining] = 0x80u;

    if ( remaining >= 56 )
    {
        processBlock( tail.data() );
        tail.fill( 0 );
    }

    const uint64_t bitLength = static_cast<uint64_t>( size ) * 8ULL;
    for ( size_t i = 0; i < 8; ++i )
    {
        tail[56 + i] = static_cast<uint8_t>( ( bitLength >> ( ( 7 - i ) * 8 ) ) & 0xFFu );
    }
    processBlock( tail.data() );

    qwr::u8string hex;
    hex.reserve( 64 );
    for ( const uint32_t word: state )
    {
        hex += fmt::format( "{:08x}", word );
    }
    return hex;
}

std::unordered_map<qwr::u8string, qwr::u8string> LoadHashCacheLocked()
{
    using json = nlohmann::json;

    std::unordered_map<qwr::u8string, qwr::u8string> cache;
    try
    {
        const auto& cachePath = GetHashCachePath();
        if ( !fs::exists( cachePath ) )
        {
            return cache;
        }

        const auto content = qwr::file::ReadFile( cachePath, CP_UTF8 );
        const auto j = json::parse( content );
        if ( !j.is_object() )
        {
            return cache;
        }

        for ( const auto& [key, value]: j.items() )
        {
            if ( value.is_string() )
            {
                cache.emplace( key, value.get<qwr::u8string>() );
            }
        }
    }
    catch ( const std::exception& /*e*/ )
    {
        cache.clear();
    }
    return cache;
}

void SaveHashCacheLocked( const std::unordered_map<qwr::u8string, qwr::u8string>& cache )
{
    using json = nlohmann::json;

    try
    {
        const auto& cachePath = GetHashCachePath();
        fs::create_directories( cachePath.parent_path() );
        const auto content = json( cache ).dump( 2 );
        qwr::file::WriteFile( cachePath, content, false );
    }
    catch ( const std::exception& e )
    {
        LogDebug( "Failed to save upload hash cache: {}", e.what() );
    }
}

std::optional<qwr::u8string> LookupHashCache( const qwr::u8string& fileHash )
{
    std::scoped_lock lock( GetHashCacheMutex() );
    const auto cache = LoadHashCacheLocked();
    if ( const auto it = cache.find( fileHash ); it != cache.end() && !it->second.empty() )
    {
        return it->second;
    }
    return std::nullopt;
}

void SaveToHashCache( const qwr::u8string& fileHash, const qwr::u8string& url )
{
    std::scoped_lock lock( GetHashCacheMutex() );
    auto cache = LoadHashCacheLocked();
    cache.insert_or_assign( fileHash, url );
    SaveHashCacheLocked( cache );
}

void RemoveFromHashCache( const qwr::u8string& fileHash )
{
    std::scoped_lock lock( GetHashCacheMutex() );
    auto cache = LoadHashCacheLocked();
    if ( cache.erase( fileHash ) > 0 )
    {
        SaveHashCacheLocked( cache );
    }
}

cpr::ProgressCallback MakeAbortProgressCallback( abort_callback& aborter )
{
    return cpr::ProgressCallback{
        [&aborter]( cpr::cpr_pf_arg_t, cpr::cpr_pf_arg_t, cpr::cpr_pf_arg_t, cpr::cpr_pf_arg_t, intptr_t ) {
            return !aborter.is_aborting() && !qwr::GlobalAbortCallback::GetInstance().is_aborting();
        }
    };
}

bool IsHttpUrl( qwr::u8string_view str )
{
    return ( str.starts_with( "https://" ) || str.starts_with( "http://" ) )
           && str.find_first_of( " \t\r\n" ) == qwr::u8string_view::npos;
}

UrlVerifyStatus VerifyUploadedUrl( const qwr::u8string& url, abort_callback& aborter )
{
    const auto resp = cpr::Get(
        cpr::Url{ url },
        cpr::Header{
            { "User-Agent", kBrowserUserAgent },
        },
        cpr::Range{ 0, 63 },
        cpr::ConnectTimeout{ kConnectTimeout },
        cpr::Timeout{ kVerifyTimeout },
        MakeAbortProgressCallback( aborter ) );

    aborter.check();
    qwr::GlobalAbortCallback::GetInstance().check();

    if ( resp.error.code != cpr::ErrorCode::OK )
    {
        LogDebug( "URL verification transient error for `{}`: {}", url, resp.error.message );
        return UrlVerifyStatus::TransientError;
    }

    if ( resp.status_code == 404 || resp.status_code == 410 || resp.status_code == 403 )
    {
        LogDebug( "URL verification confirmed dead for `{}`: status={}", url, resp.status_code );
        return UrlVerifyStatus::Dead;
    }

    const auto clIt = resp.header.find( "Content-Length" );
    const bool isZeroLength = ( clIt != resp.header.end() && TrimWhitespace( clIt->second ) == "0" );
    if ( resp.status_code == 200 || resp.status_code == 206 )
    {
        if ( resp.text.size() >= 8 && !isZeroLength )
        {
            return UrlVerifyStatus::Valid;
        }

        LogDebug(
            "URL verification confirmed empty/corrupt for `{}`: status={}, content-length={}, bytes={}",
            url,
            resp.status_code,
            ( clIt != resp.header.end() ? clIt->second : "<none>" ),
            resp.text.size() );
        return UrlVerifyStatus::Dead;
    }

    LogDebug(
        "URL verification transient HTTP status for `{}`: status={}, bytes={}",
        url,
        resp.status_code,
        resp.text.size() );
    return UrlVerifyStatus::TransientError;
}

void LogUploadResponse( const char* providerName, const cpr::Response& resp )
{
    if ( config::advanced::logWebResponses || config::advanced::logUploaderCmds )
    {
        LogDebug(
            "{} response:\n"
            "  Status: {}\n"
            "  Error: {}\n"
            "  Body: `{}`",
            providerName,
            resp.status_code,
            resp.error.message,
            TrimWhitespace( resp.text ) );
    }
}

struct UploadAttemptResult
{
    std::optional<qwr::u8string> urlOpt;
    qwr::u8string errorSummary;
};

UploadAttemptResult ValidateUploadResponse( const char* providerName, const cpr::Response& resp, abort_callback& aborter )
{
    aborter.check();
    LogUploadResponse( providerName, resp );

    if ( resp.error.code != cpr::ErrorCode::OK )
    {
        return { std::nullopt, fmt::format( "{}: network error ({})", providerName, resp.error.message ) };
    }

    if ( resp.status_code != 200 )
    {
        return { std::nullopt, fmt::format( "{}: HTTP {}", providerName, resp.status_code ) };
    }

    const auto resultUrl = TrimWhitespace( resp.text );
    if ( !IsHttpUrl( resultUrl ) )
    {
        return { std::nullopt, fmt::format( "{}: unexpected response `{}`", providerName, resultUrl.substr( 0, 80 ) ) };
    }

    if ( VerifyUploadedUrl( resultUrl, aborter ) != UrlVerifyStatus::Valid )
    {
        return { std::nullopt, fmt::format( "{}: uploaded URL failed verification (`{}`)", providerName, resultUrl ) };
    }

    return { resultUrl, {} };
}

std::optional<ArtData> GetArtData( const metadb_handle_ptr& handle, abort_callback& aborter )
{
    const auto pArtMgr = album_art_manager_v3::get();

    const auto handles = pfc::list_single_ref_t<metadb_handle_ptr>( handle );
    const auto artTypeGuid = album_art_ids::cover_front;
    const auto guids = pfc::list_single_ref_t<GUID>( artTypeGuid );

    try
    {
        const auto pArtExtractor = pArtMgr->open_v3( handles, guids, nullptr, aborter );
        if ( !pArtExtractor.is_valid() )
        {
            return std::nullopt;
        }

        const auto pArt = pArtExtractor->query( artTypeGuid, aborter );
        const auto pathOpt = [&]() -> std::optional<qwr::u8string> {
            try
            {
                const auto pPathList = pArtExtractor->query_paths( artTypeGuid, aborter );
                if ( !pPathList.is_valid() || !pPathList->get_count() )
                {
                    return std::nullopt;
                }

                qwr::u8string path = pPathList->get_path( 0 );
                if ( path == handle->get_location().get_path() )
                { // embedded art
                    return std::nullopt;
                }

                if ( constexpr qwr::u8string_view pathPrefix = "file://";
                     path.starts_with( pathPrefix ) )
                {
                    path = path.substr( pathPrefix.size() );
                }

                if ( !fs::exists( fs::u8path( path ) ) )
                {
                    return std::nullopt;
                }

                return path;
            }
            catch ( const pfc::exception& /*e*/ )
            {
                return std::nullopt;
            }
        }();

        return ArtData{ pArt, pathOpt };
    }
    catch ( const exception_album_art_not_found& /*e*/ )
    {
        return std::nullopt;
    }
    catch ( const exception_aborted& /*e*/ )
    {
        throw;
    }
    catch ( const pfc::exception& /*e*/ )
    {
        return std::nullopt;
    }
}

std::optional<ImageFormat> DetectFormatFromBytes( const uint8_t* data, size_t size )
{
    if ( size >= 8
         && data[0] == 0x89u && data[1] == 0x50u && data[2] == 0x4Eu && data[3] == 0x47u
         && data[4] == 0x0Du && data[5] == 0x0Au && data[6] == 0x1Au && data[7] == 0x0Au )
    {
        return ImageFormat{ "cover.png", "image/png" };
    }
    if ( size >= 3 && data[0] == 0xFFu && data[1] == 0xD8u && data[2] == 0xFFu )
    {
        return ImageFormat{ "cover.jpg", "image/jpeg" };
    }
    if ( size >= 6
         && data[0] == 'G' && data[1] == 'I' && data[2] == 'F' && data[3] == '8'
         && ( data[4] == '7' || data[4] == '9' ) && data[5] == 'a' )
    {
        return ImageFormat{ "cover.gif", "image/gif" };
    }
    if ( size >= 12
         && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F'
         && data[8] == 'W' && data[9] == 'E' && data[10] == 'B' && data[11] == 'P' )
    {
        return ImageFormat{ "cover.webp", "image/webp" };
    }
    if ( size >= 2 && data[0] == 'B' && data[1] == 'M' )
    {
        return ImageFormat{ "cover.bmp", "image/bmp" };
    }

    return std::nullopt;
}

ImageFormat FormatFromExtension( qwr::u8string_view rawExt )
{
    auto ext = ToLowerAscii( rawExt );
    if ( !ext.empty() && ext.front() == '.' )
    {
        ext.erase( ext.begin() );
    }

    if ( ext == "jpg" || ext == "jpeg" )
    {
        return ImageFormat{ "cover.jpg", "image/jpeg" };
    }
    if ( ext == "png" )
    {
        return ImageFormat{ "cover.png", "image/png" };
    }
    if ( ext == "gif" )
    {
        return ImageFormat{ "cover.gif", "image/gif" };
    }
    if ( ext == "webp" )
    {
        return ImageFormat{ "cover.webp", "image/webp" };
    }
    if ( ext == "bmp" )
    {
        return ImageFormat{ "cover.bmp", "image/bmp" };
    }

    return ImageFormat{ "cover.jpg", "image/jpeg" };
}

struct ScopedComInit
{
    HRESULT hr = E_FAIL;

    ScopedComInit()
    {
        hr = ::CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    }

    ~ScopedComInit()
    {
        if ( SUCCEEDED( hr ) )
        {
            ::CoUninitialize();
        }
    }

    bool IsReady() const
    {
        return SUCCEEDED( hr ) || hr == RPC_E_CHANGED_MODE;
    }
};

std::optional<std::vector<uint8_t>> CompressArtToJpeg750x750( const uint8_t* rawBytes, size_t dataSize )
{
    if ( !rawBytes || dataSize < kMinImageBytes || dataSize > static_cast<size_t>( ( std::numeric_limits<DWORD>::max )() ) )
    {
        return std::nullopt;
    }

    ScopedComInit comInit;
    if ( !comInit.IsReady() )
    {
        return std::nullopt;
    }

    CComPtr<IWICImagingFactory> factory;
    if ( FAILED( ::CoCreateInstance( CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS( &factory ) ) ) )
    {
        return std::nullopt;
    }

    CComPtr<IWICStream> inputStream;
    if ( FAILED( factory->CreateStream( &inputStream ) )
         || FAILED( inputStream->InitializeFromMemory( const_cast<BYTE*>( rawBytes ), static_cast<DWORD>( dataSize ) ) ) )
    {
        return std::nullopt;
    }

    CComPtr<IWICBitmapDecoder> decoder;
    if ( FAILED( factory->CreateDecoderFromStream( inputStream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder ) ) )
    {
        return std::nullopt;
    }

    CComPtr<IWICBitmapFrameDecode> frame;
    if ( FAILED( decoder->GetFrame( 0, &frame ) ) )
    {
        return std::nullopt;
    }

    UINT srcWidth = 0;
    UINT srcHeight = 0;
    if ( FAILED( frame->GetSize( &srcWidth, &srcHeight ) ) || srcWidth == 0 || srcHeight == 0 )
    {
        return std::nullopt;
    }

    // Center-crop non-square covers to 1:1 before scaling so 750x750 output is never stretched
    CComPtr<IWICBitmapSource> source{ frame.p };
    if ( srcWidth != srcHeight )
    {
        const UINT side = ( std::min )( srcWidth, srcHeight );
        const WICRect cropRect{
            static_cast<INT>( ( srcWidth - side ) / 2 ),
            static_cast<INT>( ( srcHeight - side ) / 2 ),
            static_cast<INT>( side ),
            static_cast<INT>( side )
        };
        CComPtr<IWICBitmapClipper> clipper;
        if ( SUCCEEDED( factory->CreateBitmapClipper( &clipper ) )
             && SUCCEEDED( clipper->Initialize( source, &cropRect ) ) )
        {
            source = clipper.p;
        }
    }

    CComPtr<IWICBitmapScaler> scaler;
    if ( FAILED( factory->CreateBitmapScaler( &scaler ) )
         || FAILED( scaler->Initialize( source, kCompressedArtSize, kCompressedArtSize, WICBitmapInterpolationModeFant ) ) )
    {
        return std::nullopt;
    }

    CComPtr<IWICFormatConverter> converter;
    if ( FAILED( factory->CreateFormatConverter( &converter ) )
         || FAILED( converter->Initialize(
                scaler,
                GUID_WICPixelFormat24bppBGR,
                WICBitmapDitherTypeNone,
                nullptr,
                0.0,
                WICBitmapPaletteTypeMedianCut ) ) )
    {
        return std::nullopt;
    }

    CComPtr<IStream> outputStream;
    if ( FAILED( ::CreateStreamOnHGlobal( nullptr, TRUE, &outputStream ) ) )
    {
        return std::nullopt;
    }

    CComPtr<IWICBitmapEncoder> encoder;
    if ( FAILED( factory->CreateEncoder( GUID_ContainerFormatJpeg, nullptr, &encoder ) )
         || FAILED( encoder->Initialize( outputStream, WICBitmapEncoderNoCache ) ) )
    {
        return std::nullopt;
    }

    CComPtr<IWICBitmapFrameEncode> frameEncode;
    CComPtr<IPropertyBag2> props;
    if ( FAILED( encoder->CreateNewFrame( &frameEncode, &props ) ) )
    {
        return std::nullopt;
    }

    if ( props )
    {
        PROPBAG2 qualityOption{};
        qualityOption.pstrName = const_cast<LPOLESTR>( L"ImageQuality" );
        VARIANT qualityValue{};
        qualityValue.vt = VT_R4;
        qualityValue.fltVal = kCompressedJpegQuality;
        props->Write( 1, &qualityOption, &qualityValue );
    }

    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat24bppBGR;
    if ( FAILED( frameEncode->Initialize( props ) )
         || FAILED( frameEncode->SetSize( kCompressedArtSize, kCompressedArtSize ) )
         || FAILED( frameEncode->SetPixelFormat( &pixelFormat ) )
         || FAILED( frameEncode->WriteSource( converter, nullptr ) )
         || FAILED( frameEncode->Commit() )
         || FAILED( encoder->Commit() ) )
    {
        return std::nullopt;
    }

    STATSTG stat{};
    if ( FAILED( outputStream->Stat( &stat, STATFLAG_NONAME ) )
         || stat.cbSize.QuadPart < static_cast<ULONGLONG>( kMinImageBytes )
         || stat.cbSize.QuadPart > static_cast<ULONGLONG>( ( std::numeric_limits<ULONG>::max )() ) )
    {
        return std::nullopt;
    }

    LARGE_INTEGER seekZero{};
    if ( FAILED( outputStream->Seek( seekZero, STREAM_SEEK_SET, nullptr ) ) )
    {
        return std::nullopt;
    }

    const auto encodedSize = static_cast<size_t>( stat.cbSize.QuadPart );
    std::vector<uint8_t> encodedBytes( encodedSize );
    ULONG bytesRead = 0;
    if ( FAILED( outputStream->Read( encodedBytes.data(), static_cast<ULONG>( encodedSize ), &bytesRead ) )
         || bytesRead < kMinImageBytes )
    {
        return std::nullopt;
    }

    encodedBytes.resize( bytesRead );
    return encodedBytes;
}

ImageFormat ResolveImageFormat( const ArtData& artData, const uint8_t* rawBytes, size_t dataSize, abort_callback& aborter )
{
    try
    {
        const auto pApi = fb2k::imageLoaderLite::get();
        const auto imageInfo = pApi->getInfo( rawBytes, dataSize, aborter );
        if ( imageInfo.mime )
        {
            const auto mime = ToLowerAscii( imageInfo.mime );
            constexpr qwr::u8string_view imagePrefix = "image/";
            if ( mime.starts_with( imagePrefix ) && mime.size() > imagePrefix.size() )
            {
                const auto subtype = mime.substr( imagePrefix.size() );
                if ( subtype == "jpeg" || subtype == "jpg" )
                {
                    return ImageFormat{ "cover.jpg", "image/jpeg" };
                }
                return ImageFormat{ "cover." + subtype, mime };
            }
        }
    }
    catch ( const exception_aborted& /*e*/ )
    {
        throw;
    }
    catch ( const pfc::exception& /*e*/ )
    {
    }

    aborter.check();

    if ( const auto magicFormatOpt = DetectFormatFromBytes( rawBytes, dataSize ); magicFormatOpt )
    {
        return *magicFormatOpt;
    }

    if ( artData.pathOpt )
    {
        const auto ext = fs::u8path( *artData.pathOpt ).extension().u8string();
        if ( !ext.empty() )
        {
            return FormatFromExtension( ext );
        }
    }

    return ImageFormat{ "cover.jpg", "image/jpeg" };
}

UploadAttemptResult UploadToFreeimage( const char* dataPtr, size_t dataSize, const ImageFormat& format, abort_callback& aborter )
{
    const auto resp = cpr::Post(
        cpr::Url{ kFreeimageUrl },
        cpr::Header{
            { "User-Agent", kAppUserAgent },
            { "Accept", "application/json" },
        },
        cpr::Multipart{
            { "key", kFreeimagePublicKey },
            { "action", "upload" },
            { "format", "json" },
            { "source", cpr::Buffer{ dataPtr, dataPtr + dataSize, fs::path{ format.filename } }, format.contentType },
        },
        cpr::ConnectTimeout{ kConnectTimeout },
        cpr::Timeout{ kUploadTimeout },
        MakeAbortProgressCallback( aborter ) );

    aborter.check();
    LogUploadResponse( "Freeimage.host", resp );

    if ( resp.error.code != cpr::ErrorCode::OK )
    {
        return { std::nullopt, fmt::format( "Freeimage.host: network error ({})", resp.error.message ) };
    }
    if ( resp.status_code != 200 )
    {
        return { std::nullopt, fmt::format( "Freeimage.host: HTTP {}", resp.status_code ) };
    }

    qwr::u8string resultUrl;
    try
    {
        const auto j = nlohmann::json::parse( resp.text );
        if ( j.contains( "image" ) && j["image"].is_object() && j["image"].contains( "url" ) && j["image"]["url"].is_string() )
        {
            resultUrl = TrimWhitespace( j["image"]["url"].get<qwr::u8string>() );
        }
    }
    catch ( const nlohmann::json::exception& e )
    {
        return { std::nullopt, fmt::format( "Freeimage.host: JSON parse error ({})", e.what() ) };
    }

    if ( !IsHttpUrl( resultUrl ) )
    {
        return { std::nullopt, "Freeimage.host: missing image URL in response" };
    }

    if ( VerifyUploadedUrl( resultUrl, aborter ) != UrlVerifyStatus::Valid )
    {
        return { std::nullopt, fmt::format( "Freeimage.host: uploaded URL failed verification (`{}`)", resultUrl ) };
    }

    return { resultUrl, {} };
}

UploadAttemptResult UploadToCatbox( const char* dataPtr, size_t dataSize, const ImageFormat& format, abort_callback& aborter )
{
    const auto resp = cpr::Post(
        cpr::Url{ kCatboxUrl },
        cpr::Header{
            { "User-Agent", kBrowserUserAgent },
            { "Accept", "*/*" },
            { "Origin", "https://catbox.moe" },
            { "Referer", "https://catbox.moe/" },
        },
        cpr::Multipart{
            { "reqtype", "fileupload" },
            { "fileToUpload", cpr::Buffer{ dataPtr, dataPtr + dataSize, fs::path{ format.filename } }, format.contentType },
        },
        cpr::ConnectTimeout{ kConnectTimeout },
        cpr::Timeout{ kUploadTimeout },
        MakeAbortProgressCallback( aborter ) );

    return ValidateUploadResponse( "Catbox", resp, aborter );
}

UploadAttemptResult UploadToLitterbox( const char* dataPtr, size_t dataSize, const ImageFormat& format, abort_callback& aborter )
{
    const auto resp = cpr::Post(
        cpr::Url{ kLitterboxUrl },
        cpr::Header{
            { "User-Agent", kAppUserAgent },
            { "Accept", "*/*" },
        },
        cpr::Multipart{
            { "reqtype", "fileupload" },
            { "time", "72h" },
            { "fileToUpload", cpr::Buffer{ dataPtr, dataPtr + dataSize, fs::path{ format.filename } }, format.contentType },
        },
        cpr::ConnectTimeout{ kConnectTimeout },
        cpr::Timeout{ kUploadTimeout },
        MakeAbortProgressCallback( aborter ) );

    return ValidateUploadResponse( "Litterbox", resp, aborter );
}

} // namespace

namespace drp
{

std::optional<qwr::u8string> UploadArt( const metadb_handle_ptr& handle, abort_callback& aborter )
{
    auto& globalAborter = qwr::GlobalAbortCallback::GetInstance();
    const auto checkAborted = [&]() {
        aborter.check();
        globalAborter.check();
    };

    checkAborted();

    const auto artDataOpt = GetArtData( handle, aborter );
    if ( !artDataOpt )
    {
        return std::nullopt;
    }
    const auto& artData = *artDataOpt;

    checkAborted();

    if ( !artData.pArtData.is_valid() || !artData.pArtData->get_ptr() || artData.pArtData->get_size() < kMinImageBytes )
    {
        LogDebug( "Album art is empty or too small to upload" );
        return std::nullopt;
    }

    const auto uploadStartTime = std::chrono::steady_clock::now();
    const auto* origBytes = static_cast<const uint8_t*>( artData.pArtData->get_ptr() );
    const size_t origSize = artData.pArtData->get_size();

    const auto compressedOpt = CompressArtToJpeg750x750( origBytes, origSize );
    const uint8_t* uploadBytes = compressedOpt ? compressedOpt->data() : origBytes;
    const size_t uploadSize = compressedOpt ? compressedOpt->size() : origSize;
    const auto* charPtr = reinterpret_cast<const char*>( uploadBytes );
    const auto logUploadSuccess = [&]( const char* sourceName, const qwr::u8string& url ) {
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - uploadStartTime )
                                   .count();
        FB2K_console_formatter() << fmt::format(
            DRP_UNDERSCORE_NAME ": Art ready via {} in {} ms ({} -> {} bytes{}): {}",
            sourceName,
            elapsedMs,
            origSize,
            uploadSize,
            ( compressedOpt ? ", 750x750 JPEG" : ", original" ),
            url );
    };

    aborter.check();

    const auto fileHash = ComputeSha256Hex( uploadBytes, uploadSize );
    if ( const auto cachedUrlOpt = LookupHashCache( fileHash ); cachedUrlOpt && IsHttpUrl( *cachedUrlOpt ) )
    {
        const auto verifyStatus = VerifyUploadedUrl( *cachedUrlOpt, aborter );
        if ( verifyStatus == UrlVerifyStatus::Valid )
        {
            logUploadSuccess( "hash cache", *cachedUrlOpt );
            return *cachedUrlOpt;
        }
        if ( verifyStatus == UrlVerifyStatus::TransientError )
        {
            logUploadSuccess( "hash cache (unverified)", *cachedUrlOpt );
            return *cachedUrlOpt;
        }

        LogDebug( "Purging dead/0-byte cached URL ({}): `{}`", fileHash.substr( 0, 12 ), *cachedUrlOpt );
        RemoveFromHashCache( fileHash );
    }

    checkAborted();

    const auto format = compressedOpt
                            ? ImageFormat{ "cover.jpg", "image/jpeg" }
                            : ResolveImageFormat( artData, origBytes, origSize, aborter );
    if ( config::advanced::logWebRequests || config::advanced::logUploaderCmds )
    {
        LogDebug(
            "Uploading art natively ({}, {}, {} bytes [original {} bytes], sha256={})",
            format.filename,
            format.contentType,
            uploadSize,
            origSize,
            fileHash.substr( 0, 12 ) );
    }

    qwr::u8string failureDetails;
    const auto appendFailure = [&failureDetails]( const qwr::u8string& detail ) {
        if ( !detail.empty() )
        {
            if ( !failureDetails.empty() )
            {
                failureDetails += "; ";
            }
            failureDetails += detail;
        }
    };

    // 1. Try Freeimage.host (Cloudflare CDN - fast for Discord's media proxy, permanent)
    aborter.check();
    if ( const auto res = UploadToFreeimage( charPtr, uploadSize, format, aborter ); res.urlOpt )
    {
        SaveToHashCache( fileHash, *res.urlOpt );
        logUploadSuccess( "Freeimage.host", *res.urlOpt );
        return *res.urlOpt;
    }
    else
    {
        appendFailure( res.errorSummary );
    }

    // 2. Fallback to Catbox.moe (up to 2 attempts)
    for ( int attempt = 1; attempt <= 2; ++attempt )
    {
        aborter.check();
        if ( const auto res = UploadToCatbox( charPtr, uploadSize, format, aborter ); res.urlOpt )
        {
            SaveToHashCache( fileHash, *res.urlOpt );
            logUploadSuccess( "Catbox", *res.urlOpt );
            return *res.urlOpt;
        }
        else
        {
            appendFailure( res.errorSummary );
        }
        if ( attempt < 2 )
        {
            aborter.sleep( 0.5 );
        }
    }

    // 3. Fallback to Litterbox (Catbox 72h host; do not save permanently in hash cache)
    aborter.check();
    if ( const auto res = UploadToLitterbox( charPtr, uploadSize, format, aborter ); res.urlOpt )
    {
        logUploadSuccess( "Litterbox", *res.urlOpt );
        return *res.urlOpt;
    }
    else
    {
        appendFailure( res.errorSummary );
    }

    throw qwr::QwrException( "Failed to upload album art ({})", failureDetails );
}

UrlVerifyStatus VerifyArtUrl( const qwr::u8string& url, abort_callback& aborter )
{
    if ( !IsHttpUrl( url ) )
    {
        return UrlVerifyStatus::Dead;
    }
    return VerifyUploadedUrl( url, aborter );
}

} // namespace drp
