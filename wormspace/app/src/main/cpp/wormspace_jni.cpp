#include <jni.h>
#include "mundo_x/wormspace_seed.hpp"
#include <exception>
using namespace mundo_x::wormspace;
static Bytes read(JNIEnv* e,jbyteArray a){
    if(!a)throw std::invalid_argument("null input");
    auto n=e->GetArrayLength(a);if(n<0||std::size_t(n)>block_size+1)throw std::invalid_argument("input limit");
    Bytes b(n);if(n)e->GetByteArrayRegion(a,0,n,reinterpret_cast<jbyte*>(b.data()));
    return b;
}
static jbyteArray write(JNIEnv* e,const Bytes& b){
    auto r=e->NewByteArray(jsize(b.size()));
    if(r&&!b.empty())e->SetByteArrayRegion(r,0,jsize(b.size()),reinterpret_cast<const jbyte*>(b.data()));
    return r;
}
static jbyteArray fail(JNIEnv* e,const std::exception& ex){
    if(!e->ExceptionCheck()){auto c=e->FindClass("java/io/IOException");if(c)e->ThrowNew(c,ex.what());}
    return nullptr;
}
extern "C" JNIEXPORT jbyteArray JNICALL Java_com_mundox_wormspace_core_SeedCore_encodeNative
(JNIEnv* e,jclass,jbyteArray raw,jlong off){
    try{if(off<0)throw std::invalid_argument("offset");return write(e,encode(read(e,raw),std::uint64_t(off)));}
    catch(const std::exception& x){return fail(e,x);}
}
extern "C" JNIEXPORT jbyteArray JNICALL Java_com_mundox_wormspace_core_SeedCore_decodeNative
(JNIEnv* e,jclass,jbyteArray record,jlong off,jint n){
    try{if(off<0||n<0)throw std::invalid_argument("span");return write(e,decode(read(e,record),std::uint64_t(off),std::size_t(n)));}
    catch(const std::exception& x){return fail(e,x);}
}
extern "C" JNIEXPORT jbyteArray JNICALL Java_com_mundox_wormspace_core_SeedCore_generateNative
(JNIEnv* e,jclass,jlong seed,jlong off,jint n){
    try{if(off<0||n<0)throw std::invalid_argument("span");return write(e,generate(std::uint64_t(seed),std::uint64_t(off),std::size_t(n)));}
    catch(const std::exception& x){return fail(e,x);}
}
