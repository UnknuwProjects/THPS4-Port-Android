// The anti-repack check declared in sigcheck.h: read the APK's own
// signing certificate through the package manager, hash it, and
// compare it with the project's. Everything goes through JNI on the
// activity SDL hands us - the same route app_host.cpp uses for its
// Java calls. Any step that fails leaves the game running (a player on
// an odd device must never be locked out by the check itself); only a
// certificate that is read successfully and does not match stops the
// boot, in main.cpp.
#include "sigcheck.h"

#include <jni.h>
#include <SDL3/SDL.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "core/log.h"

namespace {

// SHA-256 of the signing certificate every official build carries.
// The beta track and the public releases are signed with the same key,
// so one fingerprint covers them all; it was read off a shipped APK
// with apksigner. A build signed with any other key - including a
// future official one - has to have its fingerprint added here before
// it ships, or this check will stop it.
constexpr uint8_t kOfficialCertSha256[32] = {
    0x12, 0x47, 0x4f, 0x52, 0xe9, 0xb6, 0xa4, 0x61, 0xbc, 0xeb, 0x2a, 0xf6,
    0x88, 0x2a, 0x05, 0x43, 0xd8, 0xdc, 0x6e, 0x49, 0xfc, 0x8f, 0xcb, 0x06,
    0xac, 0x25, 0xde, 0x83, 0x48, 0x98, 0x85, 0xbb,
};

constexpr int kGetSigningCertificates = 0x08000000;  // PackageManager.GET_SIGNING_CERTIFICATES

std::string Hex(const uint8_t* p, size_t n) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s;
    s.reserve(2 * n);
    for (size_t i = 0; i < n; i++) {
        s += kDigits[p[i] >> 4];
        s += kDigits[p[i] & 0xf];
    }
    return s;
}

// True (with the exception cleared and a log line left) when the last
// JNI call raised: the check gives up for this boot.
bool Failed(JNIEnv* env, const char* step) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionClear();
    LOGW("sigcheck: %s raised, skipping the check", step);
    return true;
}

void Drop(JNIEnv* env, jobject ref) {
    if (ref) env->DeleteLocalRef(ref);
}

}  // namespace

namespace sigcheck {

bool Verify() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) {
        LOGW("sigcheck: no JNI environment, skipping the check");
        return true;
    }

    jclass act_cls = nullptr, pm_cls = nullptr, info_cls = nullptr, sign_cls = nullptr,
           cert_cls = nullptr, md_cls = nullptr;
    jobject pm = nullptr, info = nullptr, signing = nullptr, cert = nullptr, md = nullptr;
    jstring pkg = nullptr, alg = nullptr;
    jobjectArray signers = nullptr;
    jbyteArray cert_bytes = nullptr, digest = nullptr;
    bool ok = true;  // fail open unless a mismatch is proven below

    act_cls = env->GetObjectClass(activity);
    if (!act_cls) goto out;
    if (jmethodID mid = env->GetMethodID(act_cls, "getPackageManager",
                                         "()Landroid/content/pm/PackageManager;"))
        pm = env->CallObjectMethod(activity, mid);
    if (Failed(env, "getPackageManager") || !pm) goto out;
    if (jmethodID mid = env->GetMethodID(act_cls, "getPackageName", "()Ljava/lang/String;"))
        pkg = static_cast<jstring>(env->CallObjectMethod(activity, mid));
    if (Failed(env, "getPackageName") || !pkg) goto out;

    pm_cls = env->GetObjectClass(pm);
    if (!pm_cls) goto out;
    if (jmethodID mid = env->GetMethodID(pm_cls, "getPackageInfo",
                                         "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;"))
        info = env->CallObjectMethod(pm, mid, pkg, kGetSigningCertificates);
    if (Failed(env, "getPackageInfo") || !info) goto out;

    info_cls = env->GetObjectClass(info);
    if (!info_cls) goto out;
    if (jfieldID fid = env->GetFieldID(info_cls, "signingInfo", "Landroid/content/pm/SigningInfo;"))
        signing = env->GetObjectField(info, fid);
    if (Failed(env, "signingInfo") || !signing) goto out;

    sign_cls = env->GetObjectClass(signing);
    if (!sign_cls) goto out;
    if (jmethodID mid = env->GetMethodID(sign_cls, "getApkContentsSigners",
                                         "()[Landroid/content/pm/Signature;"))
        signers = static_cast<jobjectArray>(env->CallObjectMethod(signing, mid));
    if (Failed(env, "getApkContentsSigners") || !signers || env->GetArrayLength(signers) < 1) goto out;
    cert = env->GetObjectArrayElement(signers, 0);
    if (!cert) goto out;

    cert_cls = env->GetObjectClass(cert);
    if (!cert_cls) goto out;
    if (jmethodID mid = env->GetMethodID(cert_cls, "toByteArray", "()[B"))
        cert_bytes = static_cast<jbyteArray>(env->CallObjectMethod(cert, mid));
    if (Failed(env, "toByteArray") || !cert_bytes) goto out;

    md_cls = env->FindClass("java/security/MessageDigest");
    if (!md_cls) goto out;
    alg = env->NewStringUTF("SHA-256");
    if (jmethodID mid = env->GetStaticMethodID(md_cls, "getInstance",
                                               "(Ljava/lang/String;)Ljava/security/MessageDigest;"))
        md = env->CallStaticObjectMethod(md_cls, mid, alg);
    if (Failed(env, "MessageDigest.getInstance") || !md) goto out;
    if (jmethodID mid = env->GetMethodID(md_cls, "digest", "([B)[B"))
        digest = static_cast<jbyteArray>(env->CallObjectMethod(md, mid, cert_bytes));
    if (Failed(env, "MessageDigest.digest") || !digest) goto out;

    if (env->GetArrayLength(digest) == 32) {
        uint8_t got[32];
        env->GetByteArrayRegion(digest, 0, 32, reinterpret_cast<jbyte*>(got));
        if (std::memcmp(got, kOfficialCertSha256, 32) == 0) {
            LOGR("sigcheck: official signature, continuing");
        } else {
            LOGE("sigcheck: this APK was re-signed (signer sha256 %s) - not an official build",
                 Hex(got, 32).c_str());
            ok = false;
        }
    } else {
        LOGW("sigcheck: unexpected digest length, skipping the check");
    }

out:
    Drop(env, digest);
    Drop(env, cert_bytes);
    Drop(env, alg);
    Drop(env, md);
    Drop(env, md_cls);
    Drop(env, cert);
    Drop(env, cert_cls);
    Drop(env, signers);
    Drop(env, signing);
    Drop(env, sign_cls);
    Drop(env, info);
    Drop(env, info_cls);
    Drop(env, pkg);
    Drop(env, pm);
    Drop(env, pm_cls);
    Drop(env, act_cls);
    return ok;
}

}  // namespace sigcheck
