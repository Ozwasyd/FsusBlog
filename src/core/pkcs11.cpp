module;

#include <dlfcn.h>

module fsus.pkcs11;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.pqc;

namespace fsus::pkcs11 {

namespace {

// Standard OASIS PKCS#11 v2.40 / v3.0 / v3.2 function pointer table layout.
// Exact slot ordering matches OASIS PKCS#11 Cryptographic Token Interface Base Specification v3.2.
using Fn_C_Initialize          = CK_RV(*)(void*);
using Fn_C_Finalize            = CK_RV(*)(void*);
using Fn_C_OpenSession         = CK_RV(*)(CK_SLOT_ID, CK_FLAGS, void*, void*, CK_SESSION_HANDLE*);
using Fn_C_CloseSession        = CK_RV(*)(CK_SESSION_HANDLE);
using Fn_C_Login               = CK_RV(*)(CK_SESSION_HANDLE, CK_USER_TYPE, CK_UTF8CHAR*, CK_ULONG);
using Fn_C_Logout              = CK_RV(*)(CK_SESSION_HANDLE);
using Fn_C_CreateObject        = CK_RV(*)(CK_SESSION_HANDLE, CK_ATTRIBUTE*, CK_ULONG, CK_OBJECT_HANDLE*);
using Fn_C_DestroyObject       = CK_RV(*)(CK_SESSION_HANDLE, CK_OBJECT_HANDLE);
using Fn_C_GetAttributeValue   = CK_RV(*)(CK_SESSION_HANDLE, CK_OBJECT_HANDLE, CK_ATTRIBUTE*, CK_ULONG);
using Fn_C_FindObjectsInit     = CK_RV(*)(CK_SESSION_HANDLE, CK_ATTRIBUTE*, CK_ULONG);
using Fn_C_FindObjects         = CK_RV(*)(CK_SESSION_HANDLE, CK_OBJECT_HANDLE*, CK_ULONG, CK_ULONG*);
using Fn_C_FindObjectsFinal    = CK_RV(*)(CK_SESSION_HANDLE);
using Fn_C_EncryptInit         = CK_RV(*)(CK_SESSION_HANDLE, CK_MECHANISM*, CK_OBJECT_HANDLE);
using Fn_C_Encrypt             = CK_RV(*)(CK_SESSION_HANDLE, CK_BYTE*, CK_ULONG, CK_BYTE*, CK_ULONG*);
using Fn_C_DecryptInit         = CK_RV(*)(CK_SESSION_HANDLE, CK_MECHANISM*, CK_OBJECT_HANDLE);
using Fn_C_Decrypt             = CK_RV(*)(CK_SESSION_HANDLE, CK_BYTE*, CK_ULONG, CK_BYTE*, CK_ULONG*);
using Fn_C_SignInit            = CK_RV(*)(CK_SESSION_HANDLE, CK_MECHANISM*, CK_OBJECT_HANDLE);
using Fn_C_Sign                = CK_RV(*)(CK_SESSION_HANDLE, CK_BYTE*, CK_ULONG, CK_BYTE*, CK_ULONG*);
using Fn_C_GenerateKeyPair     = CK_RV(*)(CK_SESSION_HANDLE, CK_MECHANISM*, CK_ATTRIBUTE*, CK_ULONG,
                                          CK_ATTRIBUTE*, CK_ULONG, CK_OBJECT_HANDLE*, CK_OBJECT_HANDLE*);
using Fn_C_EncapsulateKey      = CK_RV(*)(CK_SESSION_HANDLE, CK_MECHANISM*, CK_OBJECT_HANDLE,
                                          CK_ATTRIBUTE*, CK_ULONG, CK_BYTE*, CK_ULONG*, CK_OBJECT_HANDLE*);
using Fn_C_DecapsulateKey      = CK_RV(*)(CK_SESSION_HANDLE, CK_MECHANISM*, CK_OBJECT_HANDLE,
                                          CK_ATTRIBUTE*, CK_ULONG, CK_BYTE*, CK_ULONG, CK_OBJECT_HANDLE*);
using Fn_Generic               = CK_RV(*)();

// Official OASIS PKCS#11 v3.2 CK_FUNCTION_LIST_3_2 struct layout (68 base v2.40 slots + 30 v3.0 slots + 17 v3.2 slots).
struct CK_FUNCTION_LIST_V32 {
    CK_VERSION version;
    // v2.40 (slots 0..67)
    Fn_C_Initialize        C_Initialize;          // 0
    Fn_C_Finalize          C_Finalize;            // 1
    Fn_Generic             C_GetInfo;             // 2
    Fn_Generic             C_GetFunctionList;     // 3
    Fn_Generic             C_GetSlotList;         // 4
    Fn_Generic             C_GetSlotInfo;         // 5
    Fn_Generic             C_GetTokenInfo;        // 6
    Fn_Generic             C_GetMechanismList;    // 7
    Fn_Generic             C_GetMechanismInfo;    // 8
    Fn_Generic             C_InitToken;           // 9
    Fn_Generic             C_InitPIN;             // 10
    Fn_Generic             C_SetPIN;              // 11
    Fn_C_OpenSession       C_OpenSession;         // 12
    Fn_C_CloseSession      C_CloseSession;        // 13
    Fn_Generic             C_CloseAllSessions;    // 14
    Fn_Generic             C_GetSessionInfo;      // 15
    Fn_Generic             C_GetOperationState;   // 16
    Fn_Generic             C_SetOperationState;   // 17
    Fn_C_Login             C_Login;               // 18
    Fn_C_Logout            C_Logout;              // 19
    Fn_C_CreateObject      C_CreateObject;        // 20
    Fn_Generic             C_CopyObject;          // 21
    Fn_C_DestroyObject     C_DestroyObject;       // 22
    Fn_Generic             C_GetObjectSize;       // 23
    Fn_C_GetAttributeValue C_GetAttributeValue;   // 24
    Fn_Generic             C_SetAttributeValue;   // 25
    Fn_C_FindObjectsInit   C_FindObjectsInit;     // 26
    Fn_C_FindObjects       C_FindObjects;         // 27
    Fn_C_FindObjectsFinal  C_FindObjectsFinal;    // 28
    Fn_C_EncryptInit       C_EncryptInit;         // 29
    Fn_C_Encrypt           C_Encrypt;             // 30
    Fn_Generic             C_EncryptUpdate;       // 31
    Fn_Generic             C_EncryptFinal;        // 32
    Fn_C_DecryptInit       C_DecryptInit;         // 33
    Fn_C_Decrypt           C_Decrypt;             // 34
    Fn_Generic             C_DecryptUpdate;       // 35
    Fn_Generic             C_DecryptFinal;        // 36
    Fn_Generic             C_DigestInit;          // 37
    Fn_Generic             C_Digest;              // 38
    Fn_Generic             C_DigestUpdate;        // 39
    Fn_Generic             C_DigestKey;           // 40
    Fn_Generic             C_DigestFinal;         // 41
    Fn_C_SignInit          C_SignInit;            // 42
    Fn_C_Sign              C_Sign;                // 43
    Fn_Generic             C_SignUpdate;          // 44
    Fn_Generic             C_SignFinal;           // 45
    Fn_Generic             C_SignRecoverInit;     // 46
    Fn_Generic             C_SignRecover;         // 47
    Fn_Generic             C_VerifyInit;          // 48
    Fn_Generic             C_Verify;              // 49
    Fn_Generic             C_VerifyUpdate;        // 50
    Fn_Generic             C_VerifyFinal;         // 51
    Fn_Generic             C_VerifyRecoverInit;   // 52
    Fn_Generic             C_VerifyRecover;       // 53
    Fn_Generic             C_DigestEncryptUpdate; // 54
    Fn_Generic             C_DecryptDigestUpdate; // 55
    Fn_Generic             C_SignEncryptUpdate;   // 56
    Fn_Generic             C_DecryptVerifyUpdate; // 57
    Fn_Generic             C_GenerateKey;         // 58
    Fn_C_GenerateKeyPair   C_GenerateKeyPair;     // 59
    Fn_Generic             C_WrapKey;             // 60
    Fn_Generic             C_UnwrapKey;           // 61
    Fn_Generic             C_DeriveKey;           // 62
    Fn_Generic             C_SeedRandom;          // 63
    Fn_Generic             C_GenerateRandom;      // 64
    Fn_Generic             C_GetFunctionStatus;   // 65
    Fn_Generic             C_CancelFunction;      // 66
    Fn_Generic             C_WaitForSlotEvent;    // 67
    // v3.0 additions (slots 68..97)
    Fn_Generic             C_GetInterfaceList;    // 68
    Fn_Generic             C_GetInterface;        // 69
    Fn_Generic             C_LoginUser;           // 70
    Fn_Generic             C_SessionCancel;       // 71
    Fn_Generic             C_MessageEncryptInit;  // 72
    Fn_Generic             C_EncryptMessage;      // 73
    Fn_Generic             C_EncryptMessageBegin; // 74
    Fn_Generic             C_EncryptMessageNext;  // 75
    Fn_Generic             C_MessageEncryptFinal; // 76
    Fn_Generic             C_MessageDecryptInit;  // 77
    Fn_Generic             C_DecryptMessage;      // 78
    Fn_Generic             C_DecryptMessageBegin; // 79
    Fn_Generic             C_DecryptMessageNext;  // 80
    Fn_Generic             C_MessageDecryptFinal; // 81
    Fn_Generic             C_MessageSignInit;     // 82
    Fn_Generic             C_SignMessage;         // 83
    Fn_Generic             C_SignMessageBegin;    // 84
    Fn_Generic             C_SignMessageNext;     // 85
    Fn_Generic             C_MessageSignFinal;    // 86
    Fn_Generic             C_MessageVerifyInit;   // 87
    Fn_Generic             C_VerifyMessage;       // 88
    Fn_Generic             C_VerifyMessageBegin;  // 89
    Fn_Generic             C_VerifyMessageNext;   // 90
    Fn_Generic             C_MessageVerifyFinal;  // 91
    // v3.2 additions (slots 92..106)
    Fn_C_EncapsulateKey    C_EncapsulateKey;      // 92
    Fn_C_DecapsulateKey    C_DecapsulateKey;      // 93
    Fn_Generic             C_VerifySignatureInit; // 94
    Fn_Generic             C_VerifySignature;     // 95
    Fn_Generic             C_VerifySignatureUpdate;// 96
    Fn_Generic             C_VerifySignatureFinal;// 97
    Fn_Generic             C_GetSessionValidationFlags; // 98
    Fn_Generic             C_AsyncComplete;       // 99
    Fn_Generic             C_AsyncGetID;          // 100
    Fn_Generic             C_AsyncJoin;           // 101
    Fn_Generic             C_WrapKeyAuthenticated;// 102
    Fn_Generic             C_UnwrapKeyAuthenticated;// 103
};

using Fn_C_GetFunctionList = CK_RV(*)(CK_FUNCTION_LIST_V32**);
using Fn_C_GetInterface    = CK_RV(*)(CK_UTF8CHAR*, CK_VERSION*, CK_INTERFACE**, CK_FLAGS);

[[noreturn]] void throw_ckr(std::string_view op, CK_RV rv) {
    throw std::runtime_error(std::format("PKCS#11 {} failed with CKR=0x{:08x}.", op, static_cast<unsigned long>(rv)));
}

} // namespace

struct Pkcs11Client::Impl {
    void* dl_handle = nullptr;
    CK_FUNCTION_LIST_V32* fns = nullptr;
    CK_VERSION negotiated_version{0, 0};
    CK_SESSION_HANDLE session = CK_INVALID_HANDLE;
    bool initialized_by_us = false;
    bool logged_in = false;
    mutable std::mutex mu;
};

Pkcs11Client::Pkcs11Client() noexcept = default;

Pkcs11Client::~Pkcs11Client() noexcept {
    close();
}

void Pkcs11Client::open(const Pkcs11Config& cfg, std::optional<std::string_view> pin_override) {
    close();
    if (cfg.module_path.empty()) {
        throw std::runtime_error("PKCS#11 module_path is empty.");
    }

    auto impl = std::make_unique<Impl>();
    impl->dl_handle = ::dlopen(cfg.module_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!impl->dl_handle) {
        const char* err = ::dlerror();
        throw std::runtime_error(std::format("PKCS#11 dlopen('{}') failed: {}", cfg.module_path, err ? err : "unknown"));
    }

    // Prefer PKCS#11 v3.2 C_GetInterface -> fallback to v3.0 -> fallback to C_GetFunctionList
    if (auto get_iface = reinterpret_cast<Fn_C_GetInterface>(::dlsym(impl->dl_handle, "C_GetInterface"))) {
        CK_VERSION v32{3, 2};
        CK_INTERFACE* iface = nullptr;
        CK_RV rv = get_iface(reinterpret_cast<CK_UTF8CHAR*>(const_cast<char*>("PKCS 11")), &v32, &iface, 0);
        if (rv != CKR_OK || !iface || !iface->pFunctionList) {
            rv = get_iface(reinterpret_cast<CK_UTF8CHAR*>(const_cast<char*>("PKCS 11")), nullptr, &iface, 0);
        }
        if (rv == CKR_OK && iface && iface->pFunctionList) {
            impl->fns = static_cast<CK_FUNCTION_LIST_V32*>(iface->pFunctionList);
            impl->negotiated_version = impl->fns->version;
        }
    }
    if (!impl->fns) {
        auto get_fl = reinterpret_cast<Fn_C_GetFunctionList>(::dlsym(impl->dl_handle, "C_GetFunctionList"));
        if (!get_fl) {
            ::dlclose(impl->dl_handle);
            throw std::runtime_error("PKCS#11 module exports neither C_GetInterface nor C_GetFunctionList.");
        }
        CK_RV rv = get_fl(&impl->fns);
        if (rv != CKR_OK || !impl->fns) {
            ::dlclose(impl->dl_handle);
            throw_ckr("C_GetFunctionList", rv);
        }
        impl->negotiated_version = impl->fns->version;
    }

    CK_C_INITIALIZE_ARGS init_args{};
    init_args.flags = CKF_OS_LOCKING_OK;
    CK_RV rv = impl->fns->C_Initialize(&init_args);
    if (rv == CKR_OK) {
        impl->initialized_by_us = true;
    } else if (rv != CKR_CRYPTOKI_ALREADY_INITIALIZED) {
        ::dlclose(impl->dl_handle);
        throw_ckr("C_Initialize", rv);
    }

    rv = impl->fns->C_OpenSession(cfg.slot_id, CKF_SERIAL_SESSION | CKF_RW_SESSION, nullptr, nullptr, &impl->session);
    if (rv != CKR_OK) {
        if (impl->initialized_by_us) impl->fns->C_Finalize(nullptr);
        ::dlclose(impl->dl_handle);
        throw_ckr("C_OpenSession", rv);
    }

    // Load PIN securely (prefer pin_override or 0600 pin_file) and wipe immediately after login
    sec::SecretBuffer pin_buf;
    if (pin_override && !pin_override->empty()) {
        pin_buf = sec::SecretBuffer::copy_from(as_bytes(*pin_override));
    } else if (!cfg.pin_file.empty()) {
        auto raw = sys::read_file_secure_0600(cfg.pin_file, 1024);
        while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r')) raw.pop_back();
        pin_buf = sec::SecretBuffer::copy_from(raw);
        sec::secure_zero(raw);
    }
    if (!pin_buf.empty()) {
        rv = impl->fns->C_Login(impl->session, CKU_USER, pin_buf.data(), static_cast<CK_ULONG>(pin_buf.size()));
        pin_buf.wipe_and_release();
        if (rv == CKR_OK) {
            impl->logged_in = true;
        } else if (rv != CKR_USER_ALREADY_LOGGED_IN) {
            impl->fns->C_CloseSession(impl->session);
            if (impl->initialized_by_us) impl->fns->C_Finalize(nullptr);
            ::dlclose(impl->dl_handle);
            throw_ckr("C_Login", rv);
        }
    }

    impl_ = std::move(impl);
    open_ = true;
}

void Pkcs11Client::close() noexcept {
    if (!impl_) {
        open_ = false;
        return;
    }
    std::lock_guard lk(impl_->mu);
    if (impl_->fns) {
        if (impl_->logged_in && impl_->session != CK_INVALID_HANDLE) {
            (void)impl_->fns->C_Logout(impl_->session);
        }
        if (impl_->session != CK_INVALID_HANDLE) {
            (void)impl_->fns->C_CloseSession(impl_->session);
        }
        if (impl_->initialized_by_us) {
            (void)impl_->fns->C_Finalize(nullptr);
        }
    }
    if (impl_->dl_handle) {
        ::dlclose(impl_->dl_handle);
    }
    impl_.reset();
    open_ = false;
}

bool Pkcs11Client::supports_v32_kem() const noexcept {
    if (!open_ || !impl_ || !impl_->fns) return false;
    return (impl_->negotiated_version.major > 3 ||
            (impl_->negotiated_version.major == 3 && impl_->negotiated_version.minor >= 2)) &&
           impl_->fns->C_EncapsulateKey != nullptr && impl_->fns->C_DecapsulateKey != nullptr;
}

std::optional<CK_OBJECT_HANDLE> Pkcs11Client::find_object(CK_OBJECT_CLASS cls, std::string_view label) const {
    if (!open_) throw std::runtime_error("PKCS#11 session is not open.");
    std::lock_guard lk(impl_->mu);
    CK_OBJECT_CLASS cls_val = cls;
    std::array<CK_ATTRIBUTE, 2> tmpl = {{
        {CKA_CLASS, &cls_val, sizeof(cls_val)},
        {CKA_LABEL, const_cast<char*>(label.data()), static_cast<CK_ULONG>(label.size())},
    }};
    CK_RV rv = impl_->fns->C_FindObjectsInit(impl_->session, tmpl.data(), static_cast<CK_ULONG>(tmpl.size()));
    if (rv != CKR_OK) throw_ckr("C_FindObjectsInit", rv);
    CK_OBJECT_HANDLE obj = CK_INVALID_HANDLE;
    CK_ULONG count = 0;
    rv = impl_->fns->C_FindObjects(impl_->session, &obj, 1, &count);
    (void)impl_->fns->C_FindObjectsFinal(impl_->session);
    if (rv != CKR_OK) throw_ckr("C_FindObjects", rv);
    if (count == 0) return std::nullopt;
    return obj;
}

std::vector<std::uint8_t> Pkcs11Client::get_attribute_bytes(CK_OBJECT_HANDLE obj, CK_ATTRIBUTE_TYPE type) const {
    if (!open_) throw std::runtime_error("PKCS#11 session is not open.");
    std::lock_guard lk(impl_->mu);
    CK_ATTRIBUTE attr{type, nullptr, 0};
    CK_RV rv = impl_->fns->C_GetAttributeValue(impl_->session, obj, &attr, 1);
    if (rv != CKR_OK) throw_ckr("C_GetAttributeValue(size)", rv);
    std::vector<std::uint8_t> out(attr.ulValueLen);
    attr.pValue = out.data();
    rv = impl_->fns->C_GetAttributeValue(impl_->session, obj, &attr, 1);
    if (rv != CKR_OK) throw_ckr("C_GetAttributeValue(data)", rv);
    out.resize(attr.ulValueLen);
    return out;
}

HsmMlDsa65KeyHandles Pkcs11Client::generate_ml_dsa_65_keypair(std::string_view label, bool token) const {
    if (!open_) throw std::runtime_error("PKCS#11 session is not open.");
    std::lock_guard lk(impl_->mu);
    CK_MECHANISM mech{CKM_ML_DSA_KEY_PAIR_GEN, nullptr, 0};
    CK_ML_DSA_PARAMETER_SET_TYPE param_set = CKP_ML_DSA_65;
    CK_BBOOL b_true = CK_TRUE, b_false = CK_FALSE, b_tok = token ? CK_TRUE : CK_FALSE;

    std::array<CK_ATTRIBUTE, 4> pub_tmpl = {{
        {CKA_TOKEN, &b_tok, sizeof(b_tok)},
        {CKA_VERIFY, &b_true, sizeof(b_true)},
        {CKA_PARAMETER_SET, &param_set, sizeof(param_set)},
        {CKA_LABEL, const_cast<char*>(label.data()), static_cast<CK_ULONG>(label.size())},
    }};
    std::array<CK_ATTRIBUTE, 6> priv_tmpl = {{
        {CKA_TOKEN, &b_tok, sizeof(b_tok)},
        {CKA_PRIVATE, &b_true, sizeof(b_true)},
        {CKA_SENSITIVE, &b_true, sizeof(b_true)},
        {CKA_EXTRACTABLE, &b_false, sizeof(b_false)},
        {CKA_SIGN, &b_true, sizeof(b_true)},
        {CKA_LABEL, const_cast<char*>(label.data()), static_cast<CK_ULONG>(label.size())},
    }};
    CK_OBJECT_HANDLE pub_h = CK_INVALID_HANDLE, priv_h = CK_INVALID_HANDLE;
    CK_RV rv = impl_->fns->C_GenerateKeyPair(
        impl_->session, &mech,
        pub_tmpl.data(), static_cast<CK_ULONG>(pub_tmpl.size()),
        priv_tmpl.data(), static_cast<CK_ULONG>(priv_tmpl.size()),
        &pub_h, &priv_h);
    if (rv != CKR_OK) throw_ckr("C_GenerateKeyPair(ML-DSA-65)", rv);

    HsmMlDsa65KeyHandles out{};
    out.pub_handle = pub_h;
    out.priv_handle = priv_h;
    CK_ATTRIBUTE val_attr{CKA_VALUE, out.public_key.data(), static_cast<CK_ULONG>(out.public_key.size())};
    rv = impl_->fns->C_GetAttributeValue(impl_->session, pub_h, &val_attr, 1);
    if (rv != CKR_OK || val_attr.ulValueLen != pqc::kMlDsa65PkBytes) {
        throw_ckr("C_GetAttributeValue(ML-DSA-65 pk)", rv);
    }
    return out;
}

std::array<std::uint8_t, pqc::kMlDsa65PkBytes> Pkcs11Client::read_ml_dsa_65_public_key(CK_OBJECT_HANDLE pub_handle) const {
    auto bytes = get_attribute_bytes(pub_handle, CKA_VALUE);
    if (bytes.size() != pqc::kMlDsa65PkBytes) {
        throw std::runtime_error(std::format("PKCS#11 ML-DSA-65 CKA_VALUE length mismatch: got {}.", bytes.size()));
    }
    std::array<std::uint8_t, pqc::kMlDsa65PkBytes> pk{};
    std::memcpy(pk.data(), bytes.data(), pk.size());
    return pk;
}

std::array<std::uint8_t, pqc::kMlDsa65SigBytes> Pkcs11Client::sign_ml_dsa_65(
    CK_OBJECT_HANDLE priv_handle,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx) const {
    if (!open_) throw std::runtime_error("PKCS#11 session is not open.");
    std::lock_guard lk(impl_->mu);
    CK_SIGN_ADDITIONAL_CONTEXT add_ctx{
        CKH_HEDGE_PREFERRED,
        ctx.empty() ? nullptr : const_cast<CK_BYTE*>(ctx.data()),
        static_cast<CK_ULONG>(ctx.size()),
    };
    CK_MECHANISM mech{
        CKM_ML_DSA,
        ctx.empty() ? nullptr : &add_ctx,
        ctx.empty() ? 0UL : static_cast<CK_ULONG>(sizeof(add_ctx)),
    };
    CK_RV rv = impl_->fns->C_SignInit(impl_->session, &mech, priv_handle);
    if (rv != CKR_OK) throw_ckr("C_SignInit(CKM_ML_DSA)", rv);
    std::array<std::uint8_t, pqc::kMlDsa65SigBytes> sig{};
    CK_ULONG sig_len = static_cast<CK_ULONG>(sig.size());
    rv = impl_->fns->C_Sign(
        impl_->session,
        const_cast<CK_BYTE*>(msg.data()), static_cast<CK_ULONG>(msg.size()),
        sig.data(), &sig_len);
    if (rv != CKR_OK || sig_len != pqc::kMlDsa65SigBytes) {
        throw_ckr("C_Sign(CKM_ML_DSA)", rv);
    }
    return sig;
}

HsmMlKem768KeyHandles Pkcs11Client::generate_ml_kem_768_keypair(std::string_view label, bool token) const {
    if (!open_) throw std::runtime_error("PKCS#11 session is not open.");
    std::lock_guard lk(impl_->mu);
    CK_MECHANISM mech{CKM_ML_KEM_KEY_PAIR_GEN, nullptr, 0};
    CK_ML_KEM_PARAMETER_SET_TYPE param_set = CKP_ML_KEM_768;
    CK_BBOOL b_true = CK_TRUE, b_false = CK_FALSE, b_tok = token ? CK_TRUE : CK_FALSE;

    std::array<CK_ATTRIBUTE, 4> pub_tmpl = {{
        {CKA_TOKEN, &b_tok, sizeof(b_tok)},
        {CKA_ENCAPSULATE, &b_true, sizeof(b_true)},
        {CKA_PARAMETER_SET, &param_set, sizeof(param_set)},
        {CKA_LABEL, const_cast<char*>(label.data()), static_cast<CK_ULONG>(label.size())},
    }};
    std::array<CK_ATTRIBUTE, 6> priv_tmpl = {{
        {CKA_TOKEN, &b_tok, sizeof(b_tok)},
        {CKA_PRIVATE, &b_true, sizeof(b_true)},
        {CKA_SENSITIVE, &b_true, sizeof(b_true)},
        {CKA_EXTRACTABLE, &b_false, sizeof(b_false)},
        {CKA_DECAPSULATE, &b_true, sizeof(b_true)},
        {CKA_LABEL, const_cast<char*>(label.data()), static_cast<CK_ULONG>(label.size())},
    }};
    CK_OBJECT_HANDLE pub_h = CK_INVALID_HANDLE, priv_h = CK_INVALID_HANDLE;
    CK_RV rv = impl_->fns->C_GenerateKeyPair(
        impl_->session, &mech,
        pub_tmpl.data(), static_cast<CK_ULONG>(pub_tmpl.size()),
        priv_tmpl.data(), static_cast<CK_ULONG>(priv_tmpl.size()),
        &pub_h, &priv_h);
    if (rv != CKR_OK) throw_ckr("C_GenerateKeyPair(ML-KEM-768)", rv);

    HsmMlKem768KeyHandles out{};
    out.pub_handle = pub_h;
    out.priv_handle = priv_h;
    CK_ATTRIBUTE val_attr{CKA_VALUE, out.ek.data(), static_cast<CK_ULONG>(out.ek.size())};
    rv = impl_->fns->C_GetAttributeValue(impl_->session, pub_h, &val_attr, 1);
    if (rv != CKR_OK || val_attr.ulValueLen != pqc::kMlKem768EkBytes) {
        throw_ckr("C_GetAttributeValue(ML-KEM-768 ek)", rv);
    }
    return out;
}

pqc::MlKem768EncapsResult Pkcs11Client::encapsulate_ml_kem_768(CK_OBJECT_HANDLE pub_handle) const {
    if (!supports_v32_kem()) throw std::runtime_error("PKCS#11 module does not support v3.2 C_EncapsulateKey.");
    std::lock_guard lk(impl_->mu);
    CK_MECHANISM mech{CKM_ML_KEM, nullptr, 0};
    CK_OBJECT_CLASS cls = CKO_SECRET_KEY;
    CK_KEY_TYPE kt = CKK_GENERIC_SECRET;
    CK_BBOOL b_false = CK_FALSE, b_true = CK_TRUE;
    std::array<CK_ATTRIBUTE, 5> tmpl = {{
        {CKA_CLASS, &cls, sizeof(cls)},
        {CKA_KEY_TYPE, &kt, sizeof(kt)},
        {CKA_TOKEN, &b_false, sizeof(b_false)},
        {CKA_SENSITIVE, &b_false, sizeof(b_false)},
        {CKA_EXTRACTABLE, &b_true, sizeof(b_true)},
    }};
    pqc::MlKem768EncapsResult res{};
    CK_ULONG ct_len = static_cast<CK_ULONG>(res.ct.size());
    CK_OBJECT_HANDLE ss_h = CK_INVALID_HANDLE;
    CK_RV rv = impl_->fns->C_EncapsulateKey(
        impl_->session, &mech, pub_handle,
        tmpl.data(), static_cast<CK_ULONG>(tmpl.size()),
        res.ct.data(), &ct_len, &ss_h);
    if (rv != CKR_OK || ct_len != pqc::kMlKem768CtBytes) throw_ckr("C_EncapsulateKey(ML-KEM-768)", rv);
    CK_ATTRIBUTE val_attr{CKA_VALUE, res.ss.data(), static_cast<CK_ULONG>(res.ss.size())};
    rv = impl_->fns->C_GetAttributeValue(impl_->session, ss_h, &val_attr, 1);
    (void)impl_->fns->C_DestroyObject(impl_->session, ss_h);
    if (rv != CKR_OK || val_attr.ulValueLen != pqc::kMlKem768SsBytes) throw_ckr("C_GetAttributeValue(ML-KEM ss)", rv);
    return res;
}

sec::SecretBytes<pqc::kMlKem768SsBytes> Pkcs11Client::decapsulate_ml_kem_768(
    CK_OBJECT_HANDLE priv_handle,
    std::span<const std::uint8_t, pqc::kMlKem768CtBytes> ct) const {
    if (!supports_v32_kem()) throw std::runtime_error("PKCS#11 module does not support v3.2 C_DecapsulateKey.");
    std::lock_guard lk(impl_->mu);
    CK_MECHANISM mech{CKM_ML_KEM, nullptr, 0};
    CK_OBJECT_CLASS cls = CKO_SECRET_KEY;
    CK_KEY_TYPE kt = CKK_GENERIC_SECRET;
    CK_BBOOL b_false = CK_FALSE, b_true = CK_TRUE;
    std::array<CK_ATTRIBUTE, 5> tmpl = {{
        {CKA_CLASS, &cls, sizeof(cls)},
        {CKA_KEY_TYPE, &kt, sizeof(kt)},
        {CKA_TOKEN, &b_false, sizeof(b_false)},
        {CKA_SENSITIVE, &b_false, sizeof(b_false)},
        {CKA_EXTRACTABLE, &b_true, sizeof(b_true)},
    }};
    CK_OBJECT_HANDLE ss_h = CK_INVALID_HANDLE;
    CK_RV rv = impl_->fns->C_DecapsulateKey(
        impl_->session, &mech, priv_handle,
        tmpl.data(), static_cast<CK_ULONG>(tmpl.size()),
        const_cast<CK_BYTE*>(ct.data()), static_cast<CK_ULONG>(ct.size()), &ss_h);
    if (rv != CKR_OK) throw_ckr("C_DecapsulateKey(ML-KEM-768)", rv);
    sec::SecretBytes<pqc::kMlKem768SsBytes> ss{};
    CK_ATTRIBUTE val_attr{CKA_VALUE, ss.data(), static_cast<CK_ULONG>(ss.size())};
    rv = impl_->fns->C_GetAttributeValue(impl_->session, ss_h, &val_attr, 1);
    (void)impl_->fns->C_DestroyObject(impl_->session, ss_h);
    if (rv != CKR_OK || val_attr.ulValueLen != pqc::kMlKem768SsBytes) throw_ckr("C_GetAttributeValue(ML-KEM ss)", rv);
    return ss;
}

CK_OBJECT_HANDLE Pkcs11Client::import_or_create_aes_kek(std::string_view label, std::span<const std::uint8_t, 32> key) const {
    if (auto existing = find_object(CKO_SECRET_KEY, label)) return *existing;
    std::lock_guard lk(impl_->mu);
    CK_OBJECT_CLASS cls = CKO_SECRET_KEY;
    CK_KEY_TYPE kt = CKK_AES;
    CK_BBOOL b_true = CK_TRUE, b_false = CK_FALSE;
    std::array<CK_ATTRIBUTE, 8> tmpl = {{
        {CKA_CLASS, &cls, sizeof(cls)},
        {CKA_KEY_TYPE, &kt, sizeof(kt)},
        {CKA_TOKEN, &b_true, sizeof(b_true)},
        {CKA_ENCRYPT, &b_true, sizeof(b_true)},
        {CKA_DECRYPT, &b_true, sizeof(b_true)},
        {CKA_EXTRACTABLE, &b_false, sizeof(b_false)},
        {CKA_LABEL, const_cast<char*>(label.data()), static_cast<CK_ULONG>(label.size())},
        {CKA_VALUE, const_cast<CK_BYTE*>(key.data()), static_cast<CK_ULONG>(key.size())},
    }};
    CK_OBJECT_HANDLE h = CK_INVALID_HANDLE;
    CK_RV rv = impl_->fns->C_CreateObject(impl_->session, tmpl.data(), static_cast<CK_ULONG>(tmpl.size()), &h);
    if (rv != CKR_OK) throw_ckr("C_CreateObject(AES KEK)", rv);
    return h;
}

std::vector<std::uint8_t> Pkcs11Client::aes_gcm_seal(
    CK_OBJECT_HANDLE kek_handle,
    std::span<const std::uint8_t, 12> iv,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t> plaintext) const {
    if (!open_) throw std::runtime_error("PKCS#11 session is not open.");
    std::lock_guard lk(impl_->mu);
    CK_GCM_PARAMS params{
        const_cast<CK_BYTE*>(iv.data()), 12, 96,
        aad.empty() ? nullptr : const_cast<CK_BYTE*>(aad.data()),
        static_cast<CK_ULONG>(aad.size()),
        128,
    };
    CK_MECHANISM mech{CKM_AES_GCM, &params, sizeof(params)};
    CK_RV rv = impl_->fns->C_EncryptInit(impl_->session, &mech, kek_handle);
    if (rv != CKR_OK) throw_ckr("C_EncryptInit(CKM_AES_GCM)", rv);
    std::vector<std::uint8_t> out(plaintext.size() + 16);
    CK_ULONG out_len = static_cast<CK_ULONG>(out.size());
    rv = impl_->fns->C_Encrypt(
        impl_->session,
        const_cast<CK_BYTE*>(plaintext.data()), static_cast<CK_ULONG>(plaintext.size()),
        out.data(), &out_len);
    if (rv != CKR_OK) throw_ckr("C_Encrypt(CKM_AES_GCM)", rv);
    out.resize(out_len);
    return out;
}

std::optional<std::vector<std::uint8_t>> Pkcs11Client::aes_gcm_open(
    CK_OBJECT_HANDLE kek_handle,
    std::span<const std::uint8_t, 12> iv,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t> ciphertext_and_tag) const {
    if (!open_) throw std::runtime_error("PKCS#11 session is not open.");
    if (ciphertext_and_tag.size() < 16) return std::nullopt;
    std::lock_guard lk(impl_->mu);
    CK_GCM_PARAMS params{
        const_cast<CK_BYTE*>(iv.data()), 12, 96,
        aad.empty() ? nullptr : const_cast<CK_BYTE*>(aad.data()),
        static_cast<CK_ULONG>(aad.size()),
        128,
    };
    CK_MECHANISM mech{CKM_AES_GCM, &params, sizeof(params)};
    CK_RV rv = impl_->fns->C_DecryptInit(impl_->session, &mech, kek_handle);
    if (rv != CKR_OK) return std::nullopt;
    std::vector<std::uint8_t> out(ciphertext_and_tag.size() - 16);
    CK_ULONG out_len = static_cast<CK_ULONG>(out.size());
    rv = impl_->fns->C_Decrypt(
        impl_->session,
        const_cast<CK_BYTE*>(ciphertext_and_tag.data()), static_cast<CK_ULONG>(ciphertext_and_tag.size()),
        out.data(), &out_len);
    if (rv != CKR_OK) {
        sec::secure_zero(out);
        return std::nullopt;
    }
    out.resize(out_len);
    return out;
}

} // namespace fsus::pkcs11
