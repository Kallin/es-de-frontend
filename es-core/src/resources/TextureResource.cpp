//  SPDX-License-Identifier: MIT
//
//  ES-DE Frontend
//  TextureResource.cpp
//
//  Handles textures including loading, unloading and cache management.
//

#include "resources/TextureResource.h"

#include "ImageIO.h"
#include "utils/FileSystemUtil.h"
#include "utils/StringUtil.h"

#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#define DEBUG_RASTER_CACHING false
#define DEBUG_SVG_CACHING false

namespace
{
    std::mutex sPathCacheMutex;
    std::unordered_map<std::string, std::string> sCanonicalParentCache;
    std::unordered_set<std::string> sKnownValidFiles;

    std::string resolveCanonicalPathCached(const std::string& path)
    {
        if (path.empty())
            return "";
        if (path.size() >= 2 && path[0] == ':' && path[1] == '/')
            return path;

        const std::string genericPath {Utils::FileSystem::getGenericPath(path)};
        if (genericPath.find("/../") != std::string::npos ||
            genericPath.find("/./") != std::string::npos)
            return Utils::FileSystem::getCanonicalPath(genericPath);

        const size_t slashPos {genericPath.find_last_of('/')};
        if (slashPos == std::string::npos || slashPos == 0)
            return Utils::FileSystem::getCanonicalPath(genericPath);

        bool knownNonSymlinkFile {false};
        const std::string parentDir {genericPath.substr(0, slashPos)};
        std::string canonicalParent;
        {
            std::unique_lock<std::mutex> lock {sPathCacheMutex};
            knownNonSymlinkFile = (sKnownValidFiles.find(genericPath) != sKnownValidFiles.cend());
            auto it = sCanonicalParentCache.find(parentDir);
            if (it != sCanonicalParentCache.cend())
                canonicalParent = it->second;
        }

        if (canonicalParent.empty()) {
            canonicalParent = Utils::FileSystem::getCanonicalPath(parentDir);
            if (!canonicalParent.empty()) {
                std::unique_lock<std::mutex> lock {sPathCacheMutex};
                sCanonicalParentCache.emplace(parentDir, canonicalParent);
            }
        }

        if (!canonicalParent.empty() && knownNonSymlinkFile)
            return canonicalParent + genericPath.substr(slashPos);

        if (!canonicalParent.empty() && !Utils::FileSystem::isSymlink(genericPath))
            return canonicalParent + genericPath.substr(slashPos);

        return Utils::FileSystem::getCanonicalPath(genericPath);
    }

    struct PrefetchedImage {
        size_t width {0};
        size_t height {0};
        std::vector<unsigned char> rgba;
    };

    class TexturePrefetchPool
    {
    public:
        static constexpr size_t MAX_QUEUE_SIZE {48};
        static constexpr size_t MAX_READY_ITEMS {72};
        static constexpr size_t MAX_READY_BYTES {96 * 1024 * 1024};

        void ensureStarted()
        {
            if (mStarted || mStopping)
                return;
            mStarted = true;
            for (size_t i {0}; i < 2; ++i)
                mWorkers.emplace_back(&TexturePrefetchPool::workerLoop, this);
        }

        void enqueue(const std::string& canonicalPath)
        {
            if (canonicalPath.empty())
                return;

            std::unique_lock<std::mutex> lock {mMutex};
            if (mStopping)
                return;
            ensureStarted();

            if (mReadyMap.find(canonicalPath) != mReadyMap.cend() ||
                mInFlight.find(canonicalPath) != mInFlight.cend())
                return;

            if (mQueuedSet.find(canonicalPath) != mQueuedSet.cend())
                return;

            while (mQueue.size() >= MAX_QUEUE_SIZE) {
                const std::string dropped {mQueue.back()};
                mQueue.pop_back();
                mQueuedSet.erase(dropped);
            }

            mQueue.push_front(canonicalPath);
            mQueuedSet.insert(canonicalPath);
            mWorkCv.notify_one();
        }

        bool tryTake(const std::string& canonicalPath,
                     size_t& width,
                     size_t& height,
                     std::vector<unsigned char>& outRGBA)
        {
            std::unique_lock<std::mutex> lock {mMutex};
            while (!mStopping && mInFlight.find(canonicalPath) != mInFlight.cend())
                mDoneCv.wait(lock);

            auto it = mReadyMap.find(canonicalPath);
            if (it == mReadyMap.cend())
                return false;

            width = it->second.first.width;
            height = it->second.first.height;
            outRGBA = std::move(it->second.first.rgba);
            if (mReadyBytes >= outRGBA.size())
                mReadyBytes -= outRGBA.size();
            else
                mReadyBytes = 0;

            mReadyLru.erase(it->second.second);
            mReadyMap.erase(it);
            return !outRGBA.empty() && width > 0 && height > 0;
        }

        void clear()
        {
            std::unique_lock<std::mutex> lock {mMutex};
            mQueue.clear();
            mQueuedSet.clear();
            mReadyLru.clear();
            mReadyMap.clear();
            mReadyBytes = 0;
        }

        void shutdown()
        {
            std::vector<std::thread> workers;
            {
                std::unique_lock<std::mutex> lock {mMutex};
                mStopping = true;
                mQueue.clear();
                mQueuedSet.clear();
                workers.swap(mWorkers);
            }
            mWorkCv.notify_all();
            mDoneCv.notify_all();
            for (std::thread& worker : workers) {
                if (worker.joinable())
                    worker.join();
            }
            clear();
        }

        ~TexturePrefetchPool() { shutdown(); }

    private:
        void workerLoop()
        {
            while (true) {
                std::string targetPath;
                {
                    std::unique_lock<std::mutex> lock {mMutex};
                    mWorkCv.wait(lock, [this] { return mStopping || !mQueue.empty(); });
                    if (mStopping)
                        return;
                    targetPath = std::move(mQueue.front());
                    mQueue.pop_front();
                    mQueuedSet.erase(targetPath);
                    mInFlight.insert(targetPath);
                }

                PrefetchedImage decoded;
                const ResourceData fileData {
                    ResourceManager::getInstance().getFileData(targetPath)};
                if (fileData.ptr != nullptr && fileData.length > 0) {
                    decoded.rgba = ImageIO::loadFromMemoryRGBA32(
                        fileData.ptr.get(), fileData.length, decoded.width, decoded.height);
                }

                {
                    std::unique_lock<std::mutex> lock {mMutex};
                    mInFlight.erase(targetPath);
                    if (!mStopping && !decoded.rgba.empty() && decoded.width > 0 &&
                        decoded.height > 0 && mReadyMap.find(targetPath) == mReadyMap.cend()) {
                        const size_t imgBytes {decoded.rgba.size()};
                        while (!mReadyLru.empty() && (mReadyMap.size() >= MAX_READY_ITEMS ||
                                                      (mReadyBytes + imgBytes > MAX_READY_BYTES))) {
                            const std::string& oldestKey {mReadyLru.back()};
                            auto oldIt = mReadyMap.find(oldestKey);
                            if (oldIt != mReadyMap.cend()) {
                                const size_t oldBytes {oldIt->second.first.rgba.size()};
                                mReadyBytes =
                                    (mReadyBytes >= oldBytes) ? (mReadyBytes - oldBytes) : 0;
                                mReadyMap.erase(oldIt);
                            }
                            mReadyLru.pop_back();
                        }
                        mReadyLru.push_front(targetPath);
                        mReadyBytes += imgBytes;
                        mReadyMap.emplace(targetPath,
                                          std::make_pair(std::move(decoded), mReadyLru.begin()));
                    }
                }
                mDoneCv.notify_all();
            }
        }

        std::mutex mMutex;
        std::condition_variable mWorkCv;
        std::condition_variable mDoneCv;
        std::deque<std::string> mQueue;
        std::unordered_set<std::string> mQueuedSet;
        std::unordered_set<std::string> mInFlight;
        std::list<std::string> mReadyLru;
        std::unordered_map<std::string,
                           std::pair<PrefetchedImage, std::list<std::string>::iterator>>
            mReadyMap;
        std::vector<std::thread> mWorkers;
        size_t mReadyBytes {0};
        bool mStarted {false};
        bool mStopping {false};
    };

    TexturePrefetchPool sPrefetchPool;

} // namespace

TextureResource::TextureResource(const std::string& path,
                                 float tileWidth,
                                 float tileHeight,
                                 bool tile,
                                 bool dynamic,
                                 bool linearMagnify,
                                 bool mipmapping,
                                 bool scalable)
    : mTextureData {nullptr}
    , mInvalidSVGFile {false}
    , mForceLoad {false}
{
    // Create a texture data object for this texture.
    if (!path.empty()) {
        // If there is a path then the 'dynamic' flag tells us whether to use the texture
        // data manager to manage loading/unloading of this texture.
        std::shared_ptr<TextureData> data;
        if (dynamic) {
            data = sTextureDataManager.add(this, tile);
            data->initFromPath(path);
            data->setTileSize(tileWidth, tileHeight);
            data->setLinearMagnify(linearMagnify);
            data->setMipmapping(mipmapping);
            // Force the texture manager to load it using a blocking load.
            sTextureDataManager.load(data, true);
            if (scalable)
                mInvalidSVGFile = data->getIsInvalidSVGFile();
        }
        else {
            mTextureData = std::shared_ptr<TextureData>(new TextureData(tile));
            data = mTextureData;
            data->initFromPath(path);
            data->setTileSize(tileWidth, tileHeight);
            data->setLinearMagnify(linearMagnify);
            data->setMipmapping(mipmapping);
            // Load it so we can read the width/height.
            data->load();
            if (scalable)
                mInvalidSVGFile = data->getIsInvalidSVGFile();
        }

        mSize = glm::ivec2 {static_cast<int>(data->width()), static_cast<int>(data->height())};
        mSourceSize = glm::vec2 {data->sourceWidth(), data->sourceHeight()};
    }
    else {
        // Create a texture managed by this class because it cannot be dynamically
        // loaded and unloaded. This would normally be a video texture, where the player
        // reserves a texture to later be used for the video rendering.
        mTextureData = std::shared_ptr<TextureData>(new TextureData(tile));
        mTextureData->setLinearMagnify(linearMagnify);
        mSize = glm::ivec2 {0.0f, 0.0f};
    }
    sAllTextures.insert(this);
}

TextureResource::~TextureResource()
{
    if (mTextureData == nullptr)
        sTextureDataManager.remove(this);

    sAllTextures.erase(sAllTextures.find(this));
}

void TextureResource::initFromPixels(const unsigned char* dataRGBA, size_t width, size_t height)
{
    // This is only valid if we have a local texture data object.
    assert(mTextureData != nullptr);
    mTextureData->releaseVRAM();
    mTextureData->releaseRAM();
    mTextureData->initFromRGBA(dataRGBA, width, height);
    // Cache the image dimensions.
    mSize = glm::ivec2 {static_cast<int>(width), static_cast<int>(height)};
    mSourceSize = glm::vec2 {static_cast<float>(width), static_cast<float>(height)};
}

void TextureResource::initFromMemory(const char* data, size_t length)
{
    // This is only valid if we have a local texture data object.
    assert(mTextureData != nullptr);
    mTextureData->releaseVRAM();
    mTextureData->releaseRAM();
    mTextureData->initImageFromMemory(reinterpret_cast<const unsigned char*>(data), length);
    // Get the size from the texture data.
    mSize = glm::ivec2 {static_cast<int>(mTextureData->width()),
                        static_cast<int>(mTextureData->height())};
    mSourceSize = glm::vec2 {mTextureData->sourceWidth(), mTextureData->sourceHeight()};
}

void TextureResource::manualUnload(const std::string& path, bool tile)
{
    const std::string canonicalPath {resolveCanonicalPathCached(path)};
    {
        std::unique_lock<std::mutex> lock {sPathCacheMutex};
        sKnownValidFiles.erase(Utils::FileSystem::getGenericPath(path));
        sKnownValidFiles.erase(canonicalPath);
    }

    // TODO: We always attempt to unload both the linear and nearest interpolation entries.
    // Rewrite this to only unload the requested image.
    for (auto it = sTextureMap.begin(); it != sTextureMap.end();) {
        if (std::get<0>((*it).first) == canonicalPath && std::get<1>((*it).first) == tile) {
            sTextureMap.erase(it++);
        }
        else {
            ++it;
        }
    }
}

void TextureResource::manualUnloadAll()
{
    sTextureMap.clear();
    clearCaches();
}

void TextureResource::clearCaches()
{
    {
        std::unique_lock<std::mutex> lock {sPathCacheMutex};
        sCanonicalParentCache.clear();
        sKnownValidFiles.clear();
    }
    sPrefetchPool.clear();
}

void TextureResource::markKnownValidFile(const std::string& path)
{
    if (path.empty())
        return;
    const std::string genericPath {Utils::FileSystem::getGenericPath(path)};
    std::unique_lock<std::mutex> lock {sPathCacheMutex};
    sKnownValidFiles.insert(genericPath);
}

bool TextureResource::hasKnownValidFile(const std::string& path)
{
    if (path.empty())
        return false;
    const std::string genericPath {Utils::FileSystem::getGenericPath(path)};
    std::unique_lock<std::mutex> lock {sPathCacheMutex};
    return sKnownValidFiles.find(genericPath) != sKnownValidFiles.cend();
}

void TextureResource::prefetchAsync(const std::string& path)
{
    if (path.empty() || (path.size() >= 2 && path[0] == ':' && path[1] == '/'))
        return;
    if (path.size() > 4 &&
        Utils::String::toLower(path.substr(path.size() - 4, std::string::npos)) == ".svg")
        return;

    const std::string canonicalPath {resolveCanonicalPathCached(path)};
    if (canonicalPath.empty())
        return;

    const TextureKeyType lowerKey {canonicalPath, false, false, false, false, 0, 0};
    auto mapIt = sTextureMap.lower_bound(lowerKey);
    while (mapIt != sTextureMap.cend() && std::get<0>(mapIt->first) == canonicalPath) {
        if (!mapIt->second.expired())
            return;
        ++mapIt;
    }

    sPrefetchPool.enqueue(canonicalPath);
}

bool TextureResource::tryTakePrefetchedRGBA(const std::string& canonicalPath,
                                            size_t& width,
                                            size_t& height,
                                            std::vector<unsigned char>& outRGBA)
{
    return sPrefetchPool.tryTake(canonicalPath, width, height, outRGBA);
}

void TextureResource::setExit()
{
    sPrefetchPool.shutdown();
    sTextureDataManager.setExit();
}

std::vector<unsigned char> TextureResource::getRawRGBAData()
{
    std::shared_ptr<TextureData> data {sTextureDataManager.get(this)};

    if (data)
        return data.get()->getRawRGBAData();
    else
        return std::vector<unsigned char>(0);
}

std::string TextureResource::getTextureFilePath()
{
    std::shared_ptr<TextureData> data {sTextureDataManager.get(this)};

    if (data)
        return data->getTextureFilePath();
    else
        return "";
}

bool TextureResource::isTiled() const
{
    if (mTextureData != nullptr)
        return mTextureData->getTiled();
    std::shared_ptr<TextureData> data {sTextureDataManager.get(this)};
    return data->getTiled();
}

bool TextureResource::bind(const unsigned int texUnit)
{
    if (mTextureData != nullptr) {
        mTextureData->uploadAndBind(texUnit);
        return true;
    }
    else {
        return sTextureDataManager.bind(this, texUnit);
    }
}

std::shared_ptr<TextureResource> TextureResource::get(const std::string& path,
                                                      bool tile,
                                                      bool forceLoad,
                                                      bool dynamic,
                                                      bool linearMagnify,
                                                      bool mipmapping,
                                                      size_t width,
                                                      size_t height,
                                                      float tileWidth,
                                                      float tileHeight)
{
    const std::string canonicalPath {resolveCanonicalPathCached(path)};
    if (canonicalPath.empty()) {
        std::shared_ptr<TextureResource> tex(new TextureResource(
            "", tileWidth, tileHeight, tile, false, linearMagnify, mipmapping, false));
        // Make sure we get properly deinitialized even though we do nothing on reinitialization.
        ResourceManager::getInstance().addReloadable(tex);
        return tex;
    }

    const bool isScalable {Utils::String::toLower(canonicalPath.substr(
                               canonicalPath.size() - 4, std::string::npos)) == ".svg"};

    TextureKeyType key {canonicalPath, tile, linearMagnify, mipmapping, isScalable, width, height};
    auto foundTexture = sTextureMap.find(key);

    std::string resolutionInfo;

    if (DEBUG_SVG_CACHING && isScalable) {
        resolutionInfo.append(" (resolution ")
            .append(std::to_string(width))
            .append("x")
            .append(std::to_string(height))
            .append(")");
    }

    if (foundTexture != sTextureMap.cend()) {
        if (!foundTexture->second.expired()) {
            if ((DEBUG_SVG_CACHING && isScalable) || (DEBUG_RASTER_CACHING && !isScalable)) {
                LOG(LogDebug) << "TextureResource::get(): Cache hit for "
                              << (isScalable ? "SVG" : "raster") << " image \"" << canonicalPath
                              << "\"" << resolutionInfo;
            }
            return foundTexture->second.lock();
        }
        else if ((DEBUG_SVG_CACHING && isScalable) || (DEBUG_RASTER_CACHING && !isScalable)) {
            LOG(LogDebug) << "TextureResource::get(): Cache expired for "
                          << (isScalable ? "SVG" : "raster") << " image \"" << canonicalPath << "\""
                          << resolutionInfo;
        }
    }
    else if ((DEBUG_SVG_CACHING && isScalable && width != 0.0f && height != 0.0f) ||
             (DEBUG_RASTER_CACHING && !isScalable)) {
        LOG(LogDebug) << "TextureResource::get(): Cache miss for "
                      << (isScalable ? "SVG" : "raster") << " image \"" << canonicalPath << "\""
                      << resolutionInfo;
    }

    // Need to create it.
    std::shared_ptr<TextureResource> tex {std::shared_ptr<TextureResource>(
        new TextureResource(std::get<0>(key), tileWidth, tileHeight, tile, dynamic, linearMagnify,
                            mipmapping, isScalable))};
    std::shared_ptr<TextureData> data {sTextureDataManager.get(tex.get())};

    if (!isScalable || (isScalable && width != 0.0f && height != 0.0f)) {
        if ((DEBUG_SVG_CACHING && isScalable) || (DEBUG_RASTER_CACHING && !isScalable)) {
            LOG(LogDebug) << "TextureResource::get(): Adding " << (isScalable ? "SVG" : "raster")
                          << " image to cache: \"" << canonicalPath << "\"" << resolutionInfo;
        }
        sTextureMap[key] = std::weak_ptr<TextureResource>(tex);
    }

    // Add it to the reloadable list.
    ResourceManager::getInstance().addReloadable(tex);

    // Force load it if necessary. Note that it may get dumped from VRAM if we run low.
    if (forceLoad) {
        tex->mForceLoad = forceLoad;
        data->load();
    }

    return tex;
}

void TextureResource::rasterizeAt(float width, float height)
{
    if (mTextureData != nullptr) {
        glm::vec2 textureSize {mTextureData.get()->getSize()};
        if (textureSize.x == width && textureSize.y == height &&
            !mTextureData.get()->getPendingRasterization())
            return;
    }

    std::shared_ptr<TextureData> data;
    if (mTextureData != nullptr)
        data = mTextureData;
    else
        data = sTextureDataManager.get(this);

    if (mTextureData && mTextureData.get()->getScalable())
        mSourceSize = glm::vec2 {static_cast<float>(width), static_cast<float>(height)};
    data->setSourceSize(static_cast<float>(width), static_cast<float>(height));
    if (mForceLoad || mTextureData != nullptr)
        data->load();
}

size_t TextureResource::getTotalMemUsage()
{
    size_t total {0};
    // Count up all textures that manage their own texture data.
    for (auto tex : sAllTextures) {
        if (tex->mTextureData != nullptr)
            total += tex->mTextureData->getVRAMUsage();
    }
    // Now get the committed memory from the manager.
    total += sTextureDataManager.getCommittedSize();
    // And the size of the loading queue.
    total += sTextureDataManager.getQueueSize();
    return total;
}

size_t TextureResource::getTotalTextureSize()
{
    size_t total {0};
    // Count up all textures that manage their own texture data.
    for (auto tex : sAllTextures) {
        if (tex->mTextureData != nullptr)
            total += tex->getSize().x * tex->getSize().y * 4;
    }
    // Now get the total memory from the manager.
    total += sTextureDataManager.getTotalSize();
    return total;
}

void TextureResource::unload(ResourceManager& /*rm*/)
{
    // Release the texture's resources.
    std::shared_ptr<TextureData> data;
    if (mTextureData == nullptr)
        data = sTextureDataManager.get(this);
    else
        data = mTextureData;

    data->releaseVRAM();
    data->releaseRAM();
}

void TextureResource::reload(ResourceManager& /*rm*/)
{
    // For dynamically loaded textures the texture manager will load them on demand.
    // For manually loaded textures we have to reload them here.
    if (mTextureData)
        mTextureData->load();
}
