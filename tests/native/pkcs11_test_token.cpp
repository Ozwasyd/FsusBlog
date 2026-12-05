import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;
import fsus.pqc;
import fsus.pkcs11;

using namespace fsus;
using namespace fsus::pkcs11;

namespace {

inline constexpr CK_RV CKR_GENERAL_ERROR             = 0x00000005UL;
inline constexpr CK_RV CKR_ARGUMENTS_BAD             = 0x00000007UL;
inline constexpr CK_RV CKR_ATTRIBUTE_TYPE_INVALID    = 0x00000012UL;
inline constexpr CK_RV CKR_ATTRIBUTE_SENSITIVE       = 0x00000011UL;
inline constexpr CK_RV CKR_MECHANISM_INVALID         = 0x00000070UL;
inline constexpr CK_RV CKR_OBJECT_HANDLE_INVALID     = 0x00000082UL;
inline constexpr CK_RV CKR_PIN_INCORRECT             = 0x000000A0UL;
inline constexpr CK_RV CKR_SESSION_HANDLE_INVALID    = 0x000000B3UL;
inline constexpr CK_RV CKR_USER_NOT_LOGGED_IN        = 0x00000101UL;
inline constexpr CK_RV CKR_ENCRYPTED_DATA_INVALID    = 0x00000040UL;
inline constexpr CK_RV CKR_CRYPTOKI_NOT_INITIALIZED  = 0x00000190UL;

struct TokenObject {
    CK_OBJECT_HANDLE handle = 0;
    CK_OBJECT_CLASS cls = 0;
    CK_KEY_TYPE key_type = 0;
    bool is_private = false;
    bool sensitive = false;
    bool extractable = true;
    std::string label;
    std::vector<std::uint8_t> value;
    std::unique_ptr<pqc::MlDsa65SigningContext> mldsa_ctx;
};

struct ActiveOp {
    CK_MECHANISM_TYPE mech = 0;
    CK_OBJECT_HANDLE key = 0;
    std::vector<std::uint8_t> ctx_bytes;
    std::array<std::uint8_t, 12> gcm_iv{};
    std::vector<std::uint8_t> gcm_aad;
};

struct TokenState {
    std::mutex mu;
    bool initialized = false;
    bool logged_in = false;
    std::string expected_pin = "123456";
    CK_SESSION_HANDLE next_session = 100;
    CK_OBJECT_HANDLE next_object = 1000;
    std::unordered_set<CK_SESSION_HANDLE> sessions;
    std::unordered_map<CK_OBJECT_HANDLE, TokenObject> objects;
    std::unordered_map<CK_SESSION_HANDLE, std::vector<CK_OBJECT_HANDLE>> find_results;
    std::unordered_map<CK_SESSION_HANDLE, ActiveOp> sign_ops;
    std::unordered_map<CK_SESSION_HANDLE, ActiveOp> enc_ops;
    std::unordered_map<CK_SESSION_HANDLE, ActiveOp> dec_ops;
};

TokenState& state() {
    static TokenState s;
    return s;
}

const CK_ATTRIBUTE* find_attr(const CK_ATTRIBUTE* attrs, CK_ULONG count, CK_ATTRIBUTE_TYPE type) {
    if (!attrs) return nullptr;
    for (CK_ULONG i = 0; i < count; ++i) {
        if (attrs[i].type == type) return &attrs[i];
    }
    return nullptr;
}

std::string attr_str(const CK_ATTRIBUTE* a) {
    if (!a || !a->pValue || a->ulValueLen == 0) return {};
    return std::string(static_cast<const char*>(a->pValue), a->ulValueLen);
}

CK_RV tok_Initialize(void*) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (st.initialized) return CKR_CRYPTOKI_ALREADY_INITIALIZED;
    st.initialized = true;
    return CKR_OK;
}

CK_RV tok_Finalize(void*) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.initialized) return CKR_CRYPTOKI_NOT_INITIALIZED;
    for (auto& [_, obj] : st.objects) {
        sec::secure_zero(obj.value);
        if (obj.mldsa_ctx) obj.mldsa_ctx->wipe();
    }
    st.objects.clear();
    st.sessions.clear();
    st.find_results.clear();
    st.sign_ops.clear();
    st.enc_ops.clear();
    st.dec_ops.clear();
    st.logged_in = false;
    st.initialized = false;
    return CKR_OK;
}

CK_RV tok_OpenSession(CK_SLOT_ID, CK_FLAGS, void*, void*, CK_SESSION_HANDLE* phSession) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.initialized) return CKR_CRYPTOKI_NOT_INITIALIZED;
    if (!phSession) return CKR_ARGUMENTS_BAD;
    CK_SESSION_HANDLE h = st.next_session++;
    st.sessions.insert(h);
    *phSession = h;
    return CKR_OK;
}

CK_RV tok_CloseSession(CK_SESSION_HANDLE hSession) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    st.sessions.erase(hSession);
    st.find_results.erase(hSession);
    st.sign_ops.erase(hSession);
    st.enc_ops.erase(hSession);
    st.dec_ops.erase(hSession);
    return CKR_OK;
}

CK_RV tok_Login(CK_SESSION_HANDLE hSession, CK_USER_TYPE, CK_UTF8CHAR* pPin, CK_ULONG ulPinLen) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (st.logged_in) return CKR_USER_ALREADY_LOGGED_IN;
    std::string_view pin(reinterpret_cast<const char*>(pPin), ulPinLen);
    if (!sec::ct_equal(as_bytes(pin), as_bytes(st.expected_pin))) return CKR_PIN_INCORRECT;
    st.logged_in = true;
    return CKR_OK;
}

CK_RV tok_Logout(CK_SESSION_HANDLE hSession) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    st.logged_in = false;
    return CKR_OK;
}

CK_RV tok_CreateObject(CK_SESSION_HANDLE hSession, CK_ATTRIBUTE* pTemplate, CK_ULONG ulCount, CK_OBJECT_HANDLE* phObject) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (!phObject) return CKR_ARGUMENTS_BAD;
    TokenObject obj;
    obj.handle = st.next_object++;
    if (auto* a = find_attr(pTemplate, ulCount, CKA_CLASS); a && a->ulValueLen == sizeof(CK_OBJECT_CLASS)) {
        std::memcpy(&obj.cls, a->pValue, sizeof(CK_OBJECT_CLASS));
    }
    if (auto* a = find_attr(pTemplate, ulCount, CKA_KEY_TYPE); a && a->ulValueLen == sizeof(CK_KEY_TYPE)) {
        std::memcpy(&obj.key_type, a->pValue, sizeof(CK_KEY_TYPE));
    }
    if (auto* a = find_attr(pTemplate, ulCount, CKA_LABEL)) obj.label = attr_str(a);
    if (auto* a = find_attr(pTemplate, ulCount, CKA_VALUE); a && a->pValue && a->ulValueLen > 0) {
        auto* p = static_cast<const std::uint8_t*>(a->pValue);
        obj.value.assign(p, p + a->ulValueLen);
    }
    if (auto* a = find_attr(pTemplate, ulCount, CKA_SENSITIVE); a && a->ulValueLen == 1) {
        obj.sensitive = (*static_cast<const CK_BBOOL*>(a->pValue) != CK_FALSE);
    }
    if (auto* a = find_attr(pTemplate, ulCount, CKA_EXTRACTABLE); a && a->ulValueLen == 1) {
        obj.extractable = (*static_cast<const CK_BBOOL*>(a->pValue) != CK_FALSE);
    }
    *phObject = obj.handle;
    st.objects.emplace(obj.handle, std::move(obj));
    return CKR_OK;
}

CK_RV tok_DestroyObject(CK_SESSION_HANDLE hSession, CK_OBJECT_HANDLE hObject) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    auto it = st.objects.find(hObject);
    if (it == st.objects.end()) return CKR_OBJECT_HANDLE_INVALID;
    sec::secure_zero(it->second.value);
    if (it->second.mldsa_ctx) it->second.mldsa_ctx->wipe();
    st.objects.erase(it);
    return CKR_OK;
}

CK_RV tok_GetAttributeValue(CK_SESSION_HANDLE hSession, CK_OBJECT_HANDLE hObject, CK_ATTRIBUTE* pTemplate, CK_ULONG ulCount) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    auto it = st.objects.find(hObject);
    if (it == st.objects.end()) return CKR_OBJECT_HANDLE_INVALID;
    const auto& obj = it->second;
    for (CK_ULONG i = 0; i < ulCount; ++i) {
        if (pTemplate[i].type == CKA_VALUE) {
            if (obj.sensitive || !obj.extractable) return CKR_ATTRIBUTE_SENSITIVE;
            if (!pTemplate[i].pValue) {
                pTemplate[i].ulValueLen = static_cast<CK_ULONG>(obj.value.size());
            } else if (pTemplate[i].ulValueLen < obj.value.size()) {
                return CKR_BUFFER_TOO_SMALL;
            } else {
                std::memcpy(pTemplate[i].pValue, obj.value.data(), obj.value.size());
                pTemplate[i].ulValueLen = static_cast<CK_ULONG>(obj.value.size());
            }
        } else if (pTemplate[i].type == CKA_LABEL) {
            if (!pTemplate[i].pValue) {
                pTemplate[i].ulValueLen = static_cast<CK_ULONG>(obj.label.size());
            } else if (pTemplate[i].ulValueLen < obj.label.size()) {
                return CKR_BUFFER_TOO_SMALL;
            } else {
                std::memcpy(pTemplate[i].pValue, obj.label.data(), obj.label.size());
                pTemplate[i].ulValueLen = static_cast<CK_ULONG>(obj.label.size());
            }
        } else {
            return CKR_ATTRIBUTE_TYPE_INVALID;
        }
    }
    return CKR_OK;
}

CK_RV tok_FindObjectsInit(CK_SESSION_HANDLE hSession, CK_ATTRIBUTE* pTemplate, CK_ULONG ulCount) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    std::vector<CK_OBJECT_HANDLE> hits;
    const auto* a_cls = find_attr(pTemplate, ulCount, CKA_CLASS);
    const auto* a_lbl = find_attr(pTemplate, ulCount, CKA_LABEL);
    CK_OBJECT_CLASS want_cls = 0;
    if (a_cls && a_cls->ulValueLen == sizeof(CK_OBJECT_CLASS)) {
        std::memcpy(&want_cls, a_cls->pValue, sizeof(CK_OBJECT_CLASS));
    }
    const std::string want_lbl = attr_str(a_lbl);
    for (const auto& [h, obj] : st.objects) {
        if (obj.is_private && !st.logged_in) continue;
        if (a_cls && obj.cls != want_cls) continue;
        if (a_lbl && obj.label != want_lbl) continue;
        hits.push_back(h);
    }
    st.find_results[hSession] = std::move(hits);
    return CKR_OK;
}

CK_RV tok_FindObjects(CK_SESSION_HANDLE hSession, CK_OBJECT_HANDLE* phObject, CK_ULONG ulMax, CK_ULONG* pulCount) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    auto& vec = st.find_results[hSession];
    CK_ULONG take = std::min<CK_ULONG>(ulMax, static_cast<CK_ULONG>(vec.size()));
    for (CK_ULONG i = 0; i < take; ++i) phObject[i] = vec[i];
    vec.erase(vec.begin(), vec.begin() + static_cast<std::ptrdiff_t>(take));
    *pulCount = take;
    return CKR_OK;
}

CK_RV tok_FindObjectsFinal(CK_SESSION_HANDLE hSession) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    st.find_results.erase(hSession);
    return CKR_OK;
}

CK_RV tok_GenerateKeyPair(
    CK_SESSION_HANDLE hSession, CK_MECHANISM* pMech,
    CK_ATTRIBUTE* pPubTmpl, CK_ULONG ulPubCount,
    CK_ATTRIBUTE* pPrivTmpl, CK_ULONG ulPrivCount,
    CK_OBJECT_HANDLE* phPub, CK_OBJECT_HANDLE* phPriv) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (!st.logged_in) return CKR_USER_NOT_LOGGED_IN;
    if (!pMech || !phPub || !phPriv) return CKR_ARGUMENTS_BAD;

    std::string label = attr_str(find_attr(pPrivTmpl, ulPrivCount, CKA_LABEL));
    if (label.empty()) label = attr_str(find_attr(pPubTmpl, ulPubCount, CKA_LABEL));

    if (pMech->mechanism == CKM_ML_DSA_KEY_PAIR_GEN) {
        auto kp = pqc::ml_dsa_65_keygen();
        TokenObject pub_o;
        pub_o.handle = st.next_object++;
        pub_o.cls = CKO_PUBLIC_KEY;
        pub_o.key_type = CKK_ML_DSA;
        pub_o.label = label;
        pub_o.value.assign(kp.pk.begin(), kp.pk.end());

        TokenObject priv_o;
        priv_o.handle = st.next_object++;
        priv_o.cls = CKO_PRIVATE_KEY;
        priv_o.key_type = CKK_ML_DSA;
        priv_o.is_private = true;
        priv_o.sensitive = true;
        priv_o.extractable = false; // Non-extractable private key!
        priv_o.label = label;
        priv_o.mldsa_ctx = std::make_unique<pqc::MlDsa65SigningContext>();
        if (!priv_o.mldsa_ctx->init_from_sk(kp.sk.cspan())) return CKR_GENERAL_ERROR;

        *phPub = pub_o.handle;
        *phPriv = priv_o.handle;
        st.objects.emplace(pub_o.handle, std::move(pub_o));
        st.objects.emplace(priv_o.handle, std::move(priv_o));
        return CKR_OK;
    }

    if (pMech->mechanism == CKM_ML_KEM_KEY_PAIR_GEN) {
        auto kp = pqc::ml_kem_768_keygen();
        TokenObject pub_o;
        pub_o.handle = st.next_object++;
        pub_o.cls = CKO_PUBLIC_KEY;
        pub_o.key_type = CKK_ML_KEM;
        pub_o.label = label;
        pub_o.value.assign(kp.ek.begin(), kp.ek.end());

        TokenObject priv_o;
        priv_o.handle = st.next_object++;
        priv_o.cls = CKO_PRIVATE_KEY;
        priv_o.key_type = CKK_ML_KEM;
        priv_o.is_private = true;
        priv_o.sensitive = true;
        priv_o.extractable = false;
        priv_o.label = label;
        priv_o.value.assign(kp.dk.data(), kp.dk.data() + kp.dk.size());

        *phPub = pub_o.handle;
        *phPriv = priv_o.handle;
        st.objects.emplace(pub_o.handle, std::move(pub_o));
        st.objects.emplace(priv_o.handle, std::move(priv_o));
        return CKR_OK;
    }

    return CKR_MECHANISM_INVALID;
}

CK_RV tok_SignInit(CK_SESSION_HANDLE hSession, CK_MECHANISM* pMech, CK_OBJECT_HANDLE hKey) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (!st.logged_in) return CKR_USER_NOT_LOGGED_IN;
    if (!pMech || pMech->mechanism != CKM_ML_DSA) return CKR_MECHANISM_INVALID;
    auto it = st.objects.find(hKey);
    if (it == st.objects.end() || it->second.key_type != CKK_ML_DSA || !it->second.mldsa_ctx) {
        return CKR_OBJECT_HANDLE_INVALID;
    }
    ActiveOp op;
    op.mech = CKM_ML_DSA;
    op.key = hKey;
    if (pMech->pParameter && pMech->ulParameterLen == sizeof(CK_SIGN_ADDITIONAL_CONTEXT)) {
        const auto* ac = static_cast<const CK_SIGN_ADDITIONAL_CONTEXT*>(pMech->pParameter);
        if (ac->pContext && ac->ulContextLen > 0) {
            op.ctx_bytes.assign(ac->pContext, ac->pContext + ac->ulContextLen);
        }
    }
    st.sign_ops[hSession] = std::move(op);
    return CKR_OK;
}

CK_RV tok_Sign(CK_SESSION_HANDLE hSession, CK_BYTE* pData, CK_ULONG ulDataLen, CK_BYTE* pSig, CK_ULONG* pulSigLen) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    auto oit = st.sign_ops.find(hSession);
    if (oit == st.sign_ops.end()) return CKR_GENERAL_ERROR;
    auto kit = st.objects.find(oit->second.key);
    if (kit == st.objects.end() || !kit->second.mldsa_ctx) return CKR_OBJECT_HANDLE_INVALID;
    if (!pSig) {
        *pulSigLen = static_cast<CK_ULONG>(pqc::kMlDsa65SigBytes);
        return CKR_OK;
    }
    if (*pulSigLen < pqc::kMlDsa65SigBytes) return CKR_BUFFER_TOO_SMALL;
    std::span<const std::uint8_t> msg(pData, ulDataLen);
    std::span<std::uint8_t, pqc::kMlDsa65SigBytes> out_sig(pSig, pqc::kMlDsa65SigBytes);
    const bool ok = kit->second.mldsa_ctx->sign_hedged(msg, out_sig, oit->second.ctx_bytes, true);
    st.sign_ops.erase(oit);
    if (!ok) return CKR_GENERAL_ERROR;
    *pulSigLen = static_cast<CK_ULONG>(pqc::kMlDsa65SigBytes);
    return CKR_OK;
}

CK_RV tok_EncapsulateKey(
    CK_SESSION_HANDLE hSession, CK_MECHANISM* pMech, CK_OBJECT_HANDLE hPubKey,
    CK_ATTRIBUTE*, CK_ULONG, CK_BYTE* pCt, CK_ULONG* pulCtLen, CK_OBJECT_HANDLE* phSecret) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (!pMech || pMech->mechanism != CKM_ML_KEM) return CKR_MECHANISM_INVALID;
    auto it = st.objects.find(hPubKey);
    if (it == st.objects.end() || it->second.key_type != CKK_ML_KEM || it->second.value.size() != pqc::kMlKem768EkBytes) {
        return CKR_OBJECT_HANDLE_INVALID;
    }
    if (!pCt) {
        *pulCtLen = static_cast<CK_ULONG>(pqc::kMlKem768CtBytes);
        return CKR_OK;
    }
    if (*pulCtLen < pqc::kMlKem768CtBytes) return CKR_BUFFER_TOO_SMALL;
    auto res = pqc::ml_kem_768_encaps(
        std::span<const std::uint8_t, pqc::kMlKem768EkBytes>(it->second.value.data(), pqc::kMlKem768EkBytes));
    if (!res) return CKR_GENERAL_ERROR;
    std::memcpy(pCt, res->ct.data(), pqc::kMlKem768CtBytes);
    *pulCtLen = static_cast<CK_ULONG>(pqc::kMlKem768CtBytes);

    TokenObject ss_o;
    ss_o.handle = st.next_object++;
    ss_o.cls = CKO_SECRET_KEY;
    ss_o.key_type = CKK_GENERIC_SECRET;
    ss_o.sensitive = false;
    ss_o.extractable = true;
    ss_o.value.assign(res->ss.data(), res->ss.data() + res->ss.size());
    *phSecret = ss_o.handle;
    st.objects.emplace(ss_o.handle, std::move(ss_o));
    return CKR_OK;
}

CK_RV tok_DecapsulateKey(
    CK_SESSION_HANDLE hSession, CK_MECHANISM* pMech, CK_OBJECT_HANDLE hPrivKey,
    CK_ATTRIBUTE*, CK_ULONG, CK_BYTE* pCt, CK_ULONG ulCtLen, CK_OBJECT_HANDLE* phSecret) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (!st.logged_in) return CKR_USER_NOT_LOGGED_IN;
    if (!pMech || pMech->mechanism != CKM_ML_KEM) return CKR_MECHANISM_INVALID;
    if (ulCtLen != pqc::kMlKem768CtBytes) return CKR_ARGUMENTS_BAD;
    auto it = st.objects.find(hPrivKey);
    if (it == st.objects.end() || it->second.key_type != CKK_ML_KEM || it->second.value.size() != pqc::kMlKem768DkBytes) {
        return CKR_OBJECT_HANDLE_INVALID;
    }
    auto ss = pqc::ml_kem_768_decaps(
        std::span<const std::uint8_t, pqc::kMlKem768DkBytes>(it->second.value.data(), pqc::kMlKem768DkBytes),
        std::span<const std::uint8_t, pqc::kMlKem768CtBytes>(pCt, pqc::kMlKem768CtBytes));
    if (!ss) return CKR_GENERAL_ERROR;

    TokenObject ss_o;
    ss_o.handle = st.next_object++;
    ss_o.cls = CKO_SECRET_KEY;
    ss_o.key_type = CKK_GENERIC_SECRET;
    ss_o.sensitive = false;
    ss_o.extractable = true;
    ss_o.value.assign(ss->data(), ss->data() + ss->size());
    *phSecret = ss_o.handle;
    st.objects.emplace(ss_o.handle, std::move(ss_o));
    return CKR_OK;
}

CK_RV tok_EncryptInit(CK_SESSION_HANDLE hSession, CK_MECHANISM* pMech, CK_OBJECT_HANDLE hKey) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (!pMech || pMech->mechanism != CKM_AES_GCM || !pMech->pParameter || pMech->ulParameterLen != sizeof(CK_GCM_PARAMS)) {
        return CKR_MECHANISM_INVALID;
    }
    const auto* gp = static_cast<const CK_GCM_PARAMS*>(pMech->pParameter);
    if (!gp->pIv || gp->ulIvLen != 12) return CKR_ARGUMENTS_BAD;
    ActiveOp op;
    op.mech = CKM_AES_GCM;
    op.key = hKey;
    std::memcpy(op.gcm_iv.data(), gp->pIv, 12);
    if (gp->pAAD && gp->ulAADLen > 0) op.gcm_aad.assign(gp->pAAD, gp->pAAD + gp->ulAADLen);
    st.enc_ops[hSession] = std::move(op);
    return CKR_OK;
}

CK_RV tok_Encrypt(CK_SESSION_HANDLE hSession, CK_BYTE* pData, CK_ULONG ulDataLen, CK_BYTE* pOut, CK_ULONG* pulOutLen) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    auto oit = st.enc_ops.find(hSession);
    if (oit == st.enc_ops.end()) return CKR_GENERAL_ERROR;
    auto kit = st.objects.find(oit->second.key);
    if (kit == st.objects.end() || kit->second.value.size() != 32) return CKR_OBJECT_HANDLE_INVALID;
    if (*pulOutLen < ulDataLen + 16) return CKR_BUFFER_TOO_SMALL;
    crypto::AesGcmContext ctx;
    ctx.init_aes256(std::span<const std::uint8_t, 32>(kit->second.value.data(), 32));
    std::array<std::uint8_t, 16> tag{};
    ctx.seal(oit->second.gcm_iv, oit->second.gcm_aad, std::span<const std::uint8_t>(pData, ulDataLen), pOut, tag);
    std::memcpy(pOut + ulDataLen, tag.data(), 16);
    *pulOutLen = ulDataLen + 16;
    st.enc_ops.erase(oit);
    return CKR_OK;
}

CK_RV tok_DecryptInit(CK_SESSION_HANDLE hSession, CK_MECHANISM* pMech, CK_OBJECT_HANDLE hKey) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    if (!st.sessions.contains(hSession)) return CKR_SESSION_HANDLE_INVALID;
    if (!pMech || pMech->mechanism != CKM_AES_GCM || !pMech->pParameter || pMech->ulParameterLen != sizeof(CK_GCM_PARAMS)) {
        return CKR_MECHANISM_INVALID;
    }
    const auto* gp = static_cast<const CK_GCM_PARAMS*>(pMech->pParameter);
    if (!gp->pIv || gp->ulIvLen != 12) return CKR_ARGUMENTS_BAD;
    ActiveOp op;
    op.mech = CKM_AES_GCM;
    op.key = hKey;
    std::memcpy(op.gcm_iv.data(), gp->pIv, 12);
    if (gp->pAAD && gp->ulAADLen > 0) op.gcm_aad.assign(gp->pAAD, gp->pAAD + gp->ulAADLen);
    st.dec_ops[hSession] = std::move(op);
    return CKR_OK;
}

CK_RV tok_Decrypt(CK_SESSION_HANDLE hSession, CK_BYTE* pData, CK_ULONG ulDataLen, CK_BYTE* pOut, CK_ULONG* pulOutLen) {
    auto& st = state();
    std::lock_guard lk(st.mu);
    auto oit = st.dec_ops.find(hSession);
    if (oit == st.dec_ops.end()) return CKR_GENERAL_ERROR;
    auto kit = st.objects.find(oit->second.key);
    if (kit == st.objects.end() || kit->second.value.size() != 32) return CKR_OBJECT_HANDLE_INVALID;
    if (ulDataLen < 16) return CKR_ENCRYPTED_DATA_INVALID;
    const CK_ULONG pt_len = ulDataLen - 16;
    if (*pulOutLen < pt_len) return CKR_BUFFER_TOO_SMALL;
    crypto::AesGcmContext ctx;
    ctx.init_aes256(std::span<const std::uint8_t, 32>(kit->second.value.data(), 32));
    const bool ok = ctx.open(
        oit->second.gcm_iv, oit->second.gcm_aad,
        std::span<const std::uint8_t>(pData, pt_len),
        std::span<const std::uint8_t, 16>(pData + pt_len, 16),
        pOut);
    st.dec_ops.erase(oit);
    if (!ok) {
        sec::secure_zero(pOut, pt_len);
        return CKR_ENCRYPTED_DATA_INVALID;
    }
    *pulOutLen = pt_len;
    return CKR_OK;
}

struct FunctionListExport {
    CK_VERSION version;
    void* slots[104];
};

FunctionListExport g_fn_list{};
char g_iface_name[] = "PKCS 11";
CK_INTERFACE g_iface{g_iface_name, &g_fn_list, 0};

void init_function_list() {
    static std::once_flag once;
    std::call_once(once, []() {
        g_fn_list.version = {3, 2};
        g_fn_list.slots[0]  = reinterpret_cast<void*>(&tok_Initialize);
        g_fn_list.slots[1]  = reinterpret_cast<void*>(&tok_Finalize);
        g_fn_list.slots[12] = reinterpret_cast<void*>(&tok_OpenSession);
        g_fn_list.slots[13] = reinterpret_cast<void*>(&tok_CloseSession);
        g_fn_list.slots[18] = reinterpret_cast<void*>(&tok_Login);
        g_fn_list.slots[19] = reinterpret_cast<void*>(&tok_Logout);
        g_fn_list.slots[20] = reinterpret_cast<void*>(&tok_CreateObject);
        g_fn_list.slots[22] = reinterpret_cast<void*>(&tok_DestroyObject);
        g_fn_list.slots[24] = reinterpret_cast<void*>(&tok_GetAttributeValue);
        g_fn_list.slots[26] = reinterpret_cast<void*>(&tok_FindObjectsInit);
        g_fn_list.slots[27] = reinterpret_cast<void*>(&tok_FindObjects);
        g_fn_list.slots[28] = reinterpret_cast<void*>(&tok_FindObjectsFinal);
        g_fn_list.slots[29] = reinterpret_cast<void*>(&tok_EncryptInit);
        g_fn_list.slots[30] = reinterpret_cast<void*>(&tok_Encrypt);
        g_fn_list.slots[33] = reinterpret_cast<void*>(&tok_DecryptInit);
        g_fn_list.slots[34] = reinterpret_cast<void*>(&tok_Decrypt);
        g_fn_list.slots[42] = reinterpret_cast<void*>(&tok_SignInit);
        g_fn_list.slots[43] = reinterpret_cast<void*>(&tok_Sign);
        g_fn_list.slots[59] = reinterpret_cast<void*>(&tok_GenerateKeyPair);
        g_fn_list.slots[92] = reinterpret_cast<void*>(&tok_EncapsulateKey);
        g_fn_list.slots[93] = reinterpret_cast<void*>(&tok_DecapsulateKey);
    });
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
CK_RV C_GetFunctionList(void** ppFunctionList) {
    if (!ppFunctionList) return CKR_ARGUMENTS_BAD;
    init_function_list();
    *ppFunctionList = &g_fn_list;
    return CKR_OK;
}

__attribute__((visibility("default")))
CK_RV C_GetInterface(CK_UTF8CHAR* pInterfaceName, CK_VERSION* pVersion, CK_INTERFACE** ppInterface, CK_FLAGS) {
    if (!ppInterface) return CKR_ARGUMENTS_BAD;
    if (pInterfaceName && std::string_view(reinterpret_cast<const char*>(pInterfaceName)) != "PKCS 11") {
        return CKR_ARGUMENTS_BAD;
    }
    if (pVersion && (pVersion->major > 3 || (pVersion->major == 3 && pVersion->minor > 2))) {
        return CKR_ARGUMENTS_BAD;
    }
    init_function_list();
    *ppInterface = &g_iface;
    return CKR_OK;
}

} // extern "C"
