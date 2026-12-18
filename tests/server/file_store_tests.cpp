#include "server/file_store.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <unistd.h>

namespace {

class FileStoreTests : public testing::Test {
  protected:
    void SetUp() override {
        directory = std::filesystem::temp_directory_path() /
                    ("dockbase-file-store-" + std::to_string(::getpid()));
        std::filesystem::remove_all(directory);
    }

    void TearDown() override { std::filesystem::remove_all(directory); }

    std::filesystem::path directory;
};

TEST_F(FileStoreTests, PersistsBinaryContentsAndRemovesByOpaqueId) {
    dockbase::server::FileStore store(directory);
    const std::string id = "0123456789abcdef0123456789abcdef";
    const std::string contents("a\0b\xff", 4);
    store.write(id, contents);
    EXPECT_EQ(store.read(id, 4), contents);
    store.remove(id);
    EXPECT_THROW((void)store.read(id, 4), std::system_error);
}

TEST_F(FileStoreTests, RefusesToOverwriteExistingOpaqueFile) {
    dockbase::server::FileStore store(directory);
    const std::string id = "0123456789abcdef0123456789abcdef";
    store.write(id, "original");
    EXPECT_THROW(store.write(id, "replacement"), std::system_error);
    EXPECT_EQ(store.read(id, 32), "original");
}

TEST_F(FileStoreTests, RejectsPathTraversalAndOversizedFiles) {
    dockbase::server::FileStore store(directory);
    EXPECT_THROW(store.write("../secret", "data"), std::invalid_argument);
    const std::string id = "abcdef0123456789abcdef0123456789";
    store.write(id, "12345");
    EXPECT_THROW((void)store.read(id, 4), std::system_error);
}

TEST_F(FileStoreTests, DoesNotFollowSymlinkForStoredFile) {
    dockbase::server::FileStore store(directory);
    const std::string id = "abcdef0123456789abcdef0123456789";
    const auto outside = directory.parent_path() / (directory.filename().string() + "-outside");
    std::filesystem::create_directories(directory);
    std::filesystem::copy_file(__FILE__, outside,
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::create_symlink(outside, directory / id);
    EXPECT_THROW((void)store.read(id, 1024 * 1024), std::system_error);
    std::filesystem::remove(outside);
}

} // namespace
