export module fsus.pkcs11;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.pqc;

export namespace fsus::pkcs11 {

// =============================================================================
// OASIS PKCS#11 v3.2 Pure C++23 ABI Definitions (Zero External Headers/Link)
// =============================================================================
using CK_ULONG         = unsigned long;
using CK_LONG          = long;
using CK_BYTE          = unsigned char;
using CK_BBOOL         = unsigned char;
using CK_UTF8CHAR      = unsigned char;
using CK_FLAGS         = CK_ULONG;
using CK_RV            = CK_ULONG;
using CK_SLOT_ID       = CK_ULONG;
using CK_SESSION_HANDLE= CK_ULONG;
using CK_OBJECT_HANDLE = CK_ULONG;
using CK_USER_TYPE     = CK_ULONG;
using CK_ATTRIBUTE_TYPE= CK_ULONG;
using CK_OBJECT_CLASS  = CK_ULONG;
using CK_KEY_TYPE      = CK_ULONG;
using CK_MECHANISM_TYPE= CK_ULONG;
using CK_HEDGE_TYPE    = CK_ULONG;
using CK_ML_DSA_PARAMETER_SET_TYPE = CK_ULONG;
using CK_ML_KEM_PARAMETER_SET_TYPE = CK_ULONG;

inline constexpr CK_BBOOL CK_FALSE = 0;
inline constexpr CK_BBOOL CK_TRUE  = 1;
inline constexpr CK_OBJECT_HANDLE CK_INVALID_HANDLE = 0;

// Return values
inline constexpr CK_RV CKR_OK                        = 0x00000000UL;
inline constexpr CK_RV CKR_CRYPTOKI_ALREADY_INITIALIZED = 0x00000191UL;
inline constexpr CK_RV CKR_USER_ALREADY_LOGGED_IN    = 0x00000100UL;
inline constexpr CK_RV CKR_BUFFER_TOO_SMALL          = 0x00000150UL;

// User & Session flags
inline constexpr CK_USER_TYPE CKU_USER               = 1UL;
inline constexpr CK_FLAGS CKF_RW_SESSION             = 0x00000002UL;
inline constexpr CK_FLAGS CKF_SERIAL_SESSION         = 0x00000004UL;
inline constexpr CK_FLAGS CKF_OS_LOCKING_OK          = 0x00000002UL;

// Object classes
inline constexpr CK_OBJECT_CLASS CKO_PUBLIC_KEY      = 0x00000002UL;
inline constexpr CK_OBJECT_CLASS CKO_PRIVATE_KEY     = 0x00000003UL;
inline constexpr CK_OBJECT_CLASS CKO_SECRET_KEY      = 0x00000004UL;

// Key types (OASIS PKCS#11 v3.2)
inline constexpr CK_KEY_TYPE CKK_GENERIC_SECRET      = 0x00000010UL;
inline constexpr CK_KEY_TYPE CKK_AES                 = 0x0000001FUL;
inline constexpr CK_KEY_TYPE CKK_ML_KEM              = 0x00000049UL;
inline constexpr CK_KEY_TYPE CKK_ML_DSA              = 0x0000004AUL;

// Parameter sets (OASIS PKCS#11 v3.2)
inline constexpr CK_ML_DSA_PARAMETER_SET_TYPE CKP_ML_DSA_44  = 0x00000001UL;
inline constexpr CK_ML_DSA_PARAMETER_SET_TYPE CKP_ML_DSA_65  = 0x00000002UL;
inline constexpr CK_ML_DSA_PARAMETER_SET_TYPE CKP_ML_DSA_87  = 0x00000003UL;
inline constexpr CK_ML_KEM_PARAMETER_SET_TYPE CKP_ML_KEM_512 = 0x00000001UL;
inline constexpr CK_ML_KEM_PARAMETER_SET_TYPE CKP_ML_KEM_768 = 0x00000002UL;
inline constexpr CK_ML_KEM_PARAMETER_SET_TYPE CKP_ML_KEM_1024= 0x00000003UL;

// Attributes
inline constexpr CK_ATTRIBUTE_TYPE CKA_CLASS         = 0x00000000UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_TOKEN         = 0x00000001UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_PRIVATE       = 0x00000002UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_LABEL         = 0x00000003UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_VALUE         = 0x00000011UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_KEY_TYPE      = 0x00000100UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_SENSITIVE     = 0x00000103UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_ENCRYPT       = 0x00000104UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_DECRYPT       = 0x00000105UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_WRAP          = 0x00000106UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_UNWRAP        = 0x00000107UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_SIGN          = 0x00000108UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_VERIFY        = 0x0000010AUL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_VALUE_LEN     = 0x00000161UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_EXTRACTABLE   = 0x00000162UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_PARAMETER_SET = 0x0000061DUL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_ENCAPSULATE   = 0x00000633UL;
inline constexpr CK_ATTRIBUTE_TYPE CKA_DECAPSULATE   = 0x00000634UL;

// Mechanisms (OASIS PKCS#11 v3.2)
inline constexpr CK_MECHANISM_TYPE CKM_ML_KEM_KEY_PAIR_GEN = 0x0000000FUL;
inline constexpr CK_MECHANISM_TYPE CKM_ML_KEM              = 0x00000017UL;
inline constexpr CK_MECHANISM_TYPE CKM_ML_DSA_KEY_PAIR_GEN = 0x0000001CUL;
inline constexpr CK_MECHANISM_TYPE CKM_ML_DSA              = 0x0000001DUL;
inline constexpr CK_MECHANISM_TYPE CKM_AES_GCM             = 0x00001087UL;
inline constexpr CK_MECHANISM_TYPE CKM_AES_KEY_WRAP        = 0x00002109UL;

// Hedge variants for CK_SIGN_ADDITIONAL_CONTEXT (PKCS#11 v3.2)
inline constexpr CK_HEDGE_TYPE CKH_HEDGE_PREFERRED        = 0x00000000UL;
inline constexpr CK_HEDGE_TYPE CKH_HEDGE_REQUIRED         = 0x00000001UL;
inline constexpr CK_HEDGE_TYPE CKH_DETERMINISTIC_REQUIRED = 0x00000002UL;

struct CK_VERSION {
    CK_BYTE major;
    CK_BYTE minor;
};

struct CK_ATTRIBUTE {
    CK_ATTRIBUTE_TYPE type;
    void* pValue;
    CK_ULONG ulValueLen;
};

struct CK_MECHANISM {
    CK_MECHANISM_TYPE mechanism;
    void* pParameter;
    CK_ULONG ulParameterLen;
};

struct CK_C_INITIALIZE_ARGS {
    void* CreateMutex;
    void* DestroyMutex;
    void* LockMutex;
    void* UnlockMutex;
    CK_FLAGS flags;
    void* pReserved;
};

struct CK_GCM_PARAMS {
    CK_BYTE* pIv;
    CK_ULONG ulIvLen;
    CK_ULONG ulIvBits;
    CK_BYTE* pAAD;
    CK_ULONG ulAADLen;
    CK_ULONG ulTagBits;
};

struct CK_SIGN_ADDITIONAL_CONTEXT {
    CK_HEDGE_TYPE hedgeVariant;
    CK_BYTE* pContext;
    CK_ULONG ulContextLen;
};

struct CK_INTERFACE {
    char* pInterfaceName;
    void* pFunctionList;
    CK_FLAGS flags;
};

// Dynamic PKCS#11 v3.2 configuration
struct Pkcs11Config {
    std::string module_path{};
    CK_SLOT_ID slot_id = 0;
    std::string pin_file{};
    std::string key_label{};
};

struct HsmMlDsa65KeyHandles {
    CK_OBJECT_HANDLE pub_handle = CK_INVALID_HANDLE;
    CK_OBJECT_HANDLE priv_handle = CK_INVALID_HANDLE;
    std::array<std::uint8_t, pqc::kMlDsa65PkBytes> public_key{};
};

struct HsmMlKem768KeyHandles {
    CK_OBJECT_HANDLE pub_handle = CK_INVALID_HANDLE;
    CK_OBJECT_HANDLE priv_handle = CK_INVALID_HANDLE;
    std::array<std::uint8_t, pqc::kMlKem768EkBytes> ek{};
};

// Thread-safe dynamic PKCS#11 v3.2 HSM client loaded at runtime via POSIX dlopen().
class Pkcs11Client {
public:
    Pkcs11Client() noexcept;
    ~Pkcs11Client() noexcept;

    Pkcs11Client(const Pkcs11Client&) = delete;
    Pkcs11Client& operator=(const Pkcs11Client&) = delete;

    // Loads module, initializes PKCS#11 (prefers v3.2 C_GetInterface), opens RW session, logs in with PIN.
    void open(const Pkcs11Config& cfg, std::optional<std::string_view> pin_override = std::nullopt);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return open_; }
    [[nodiscard]] bool supports_v32_kem() const noexcept;

    // Object lookup
    [[nodiscard]] std::optional<CK_OBJECT_HANDLE> find_object(CK_OBJECT_CLASS cls, std::string_view label) const;
    [[nodiscard]] std::vector<std::uint8_t> get_attribute_bytes(CK_OBJECT_HANDLE obj, CK_ATTRIBUTE_TYPE type) const;

    // ML-DSA-65 operations inside HSM (private key never leaves token!)
    [[nodiscard]] HsmMlDsa65KeyHandles generate_ml_dsa_65_keypair(std::string_view label, bool token = true) const;
    [[nodiscard]] std::array<std::uint8_t, pqc::kMlDsa65PkBytes> read_ml_dsa_65_public_key(CK_OBJECT_HANDLE pub_handle) const;
    [[nodiscard]] std::array<std::uint8_t, pqc::kMlDsa65SigBytes> sign_ml_dsa_65(
        CK_OBJECT_HANDLE priv_handle,
        std::span<const std::uint8_t> msg,
        std::span<const std::uint8_t> ctx = {}) const;

    // ML-KEM-768 operations inside HSM (PKCS#11 v3.2 C_EncapsulateKey / C_DecapsulateKey)
    [[nodiscard]] HsmMlKem768KeyHandles generate_ml_kem_768_keypair(std::string_view label, bool token = true) const;
    [[nodiscard]] pqc::MlKem768EncapsResult encapsulate_ml_kem_768(CK_OBJECT_HANDLE pub_handle) const;
    [[nodiscard]] sec::SecretBytes<pqc::kMlKem768SsBytes> decapsulate_ml_kem_768(
        CK_OBJECT_HANDLE priv_handle,
        std::span<const std::uint8_t, pqc::kMlKem768CtBytes> ct) const;

    // HSM AES-256 KEK wrap/unwrap (CKM_AES_KEY_WRAP) & AES-256-GCM (CKM_AES_GCM)
    [[nodiscard]] CK_OBJECT_HANDLE import_or_create_aes_kek(std::string_view label, std::span<const std::uint8_t, 32> key) const;
    [[nodiscard]] std::vector<std::uint8_t> aes_gcm_seal(
        CK_OBJECT_HANDLE kek_handle,
        std::span<const std::uint8_t, 12> iv,
        std::span<const std::uint8_t> aad,
        std::span<const std::uint8_t> plaintext) const;
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> aes_gcm_open(
        CK_OBJECT_HANDLE kek_handle,
        std::span<const std::uint8_t, 12> iv,
        std::span<const std::uint8_t> aad,
        std::span<const std::uint8_t> ciphertext_and_tag) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool open_ = false;
};

} // namespace fsus::pkcs11
