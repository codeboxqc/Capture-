#include <windows.h>
#include <shlobj.h>
#include <iostream>
#include <string>
#include <filesystem>

// Get the user data folder path (LocalAppData/RecordingEngine) for Microsoft Store compatibility
std::string GetUserDataFolderPath() {
    PWSTR path = nullptr;
    std::string result = "";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)) && path) {
        std::filesystem::path fsPath(path);
        fsPath /= "RecordingEngine";
        
        std::error_code ec;
        if (!std::filesystem::exists(fsPath, ec)) {
            std::filesystem::create_directories(fsPath, ec);
        }
        
        int size = WideCharToMultiByte(CP_UTF8, 0, fsPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size > 1) {
            result.resize(size - 1);
            WideCharToMultiByte(CP_UTF8, 0, fsPath.c_str(), -1, &result[0], size, nullptr, nullptr);
        } else {
            result = fsPath.string();
        }
        CoTaskMemFree(path);
    } else {
        // Fallback to temp directory if AppData fails
        std::error_code ec;
        auto tempDir = std::filesystem::temp_directory_path(ec) / "RecordingEngine";
        if (!ec) {
            std::filesystem::create_directories(tempDir, ec);
            result = tempDir.string();
        } else {
            result = ".";
        }
    }
    return result;
}

// Get the user's Videos folder path (with safe user-writable fallback instead of C:\ root)
std::string GetDefaultVideoFolderPath() {
    PWSTR path = nullptr;
    std::string result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &path)) && path) {
        std::filesystem::path fsPath(path);
        CoTaskMemFree(path);

        std::error_code ec;
        if (!std::filesystem::exists(fsPath, ec)) {
            std::filesystem::create_directories(fsPath, ec);
        }
        if (!ec && std::filesystem::exists(fsPath, ec)) {
            int size = WideCharToMultiByte(CP_UTF8, 0, fsPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (size > 1) {
                result.resize(size - 1);
                WideCharToMultiByte(CP_UTF8, 0, fsPath.c_str(), -1, &result[0], size, nullptr, nullptr);
                return result;
            }
            return fsPath.string();
        }
    }

    // Microsoft Store-safe fallback inside LocalAppData
    std::filesystem::path fallback = std::filesystem::path(GetUserDataFolderPath()) / "Videos";
    std::error_code ec;
    std::filesystem::create_directories(fallback, ec);
    return fallback.string();
}

// Get the user's Pictures folder path (with safe user-writable fallback instead of C:\ root)
std::string GetDefaultPicturesFolderPath() {
    PWSTR path = nullptr;
    std::string result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &path)) && path) {
        std::filesystem::path fsPath(path);
        CoTaskMemFree(path);

        std::error_code ec;
        if (!std::filesystem::exists(fsPath, ec)) {
            std::filesystem::create_directories(fsPath, ec);
        }
        if (!ec && std::filesystem::exists(fsPath, ec)) {
            int size = WideCharToMultiByte(CP_UTF8, 0, fsPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (size > 1) {
                result.resize(size - 1);
                WideCharToMultiByte(CP_UTF8, 0, fsPath.c_str(), -1, &result[0], size, nullptr, nullptr);
                return result;
            }
            return fsPath.string();
        }
    }

    // Microsoft Store-safe fallback inside LocalAppData
    std::filesystem::path fallback = std::filesystem::path(GetUserDataFolderPath()) / "Pictures";
    std::error_code ec;
    std::filesystem::create_directories(fallback, ec);
    return fallback.string();
}

// Microsoft Store Compliance: Do not attempt privileged token manipulation (SE_LOCK_MEMORY_NAME)
void EnableLargePages() {
    // Intentionally a no-op for Microsoft Store compliance and standard user account compatibility.
}



 


/*

 

// Set multimedia priority
void SetMultimediaPriority(HANDLE thread) {
    DWORD taskIndex = 0;
    HANDLE task = AvSetMmThreadCharacteristics(L"Pro Audio", &taskIndex);
    if (task) {
        AvSetMmThreadPriority(task, AVRT_PRIORITY_HIGH);
    }
}

// Use GPU timing queries for latency monitoring
ID3D12QueryHeap* m_timestampHeap;
ID3D12Resource* m_timestampReadbackBuffer;

void SetupGPUTiming() {
    D3D12_QUERY_HEAP_DESC heapDesc = {};
    heapDesc.Count = 256;
    heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    m_device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_timestampHeap));
}

// Query optimal NVMe settings
void OptimizeNVMe() {
    // Get disk performance characteristics
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    
    DEVICE_SEEK_PENALTY_DESCRIPTOR seek;
    DWORD bytesReturned;
    
    DeviceIoControl(hDrive, IOCTL_STORAGE_QUERY_PROPERTY,
        &query, sizeof(query),
        &seek, sizeof(seek),
        &bytesReturned, nullptr);
}

*/