// Referencia C con la misma ABI, comprobaciones de rango y formatos que MX.
#include <stdint.h>
#include <string.h>
typedef uint64_t u;
#define ARGS uint8_t *m, u size, u *err, u p
#define CHECK(a,n) do { if ((a)>size || (n)>size-(a)) { *err=1; return 0; } } while(0)
u c_leer32(ARGS){
    CHECK(p,4);
    uint32_t x;
    memcpy(&x,m+p,4);
    return __builtin_bswap32(x);
}
u c_guardar64(ARGS,u x){
    CHECK(p,8);
    u y=__builtin_bswap64(x);
    memcpy(m+p,&y,8);
    return 0;
}
u c_buscar(ARGS,u n,u x){
    CHECK(p,n);
    if(!n) return 0;
    uint8_t *r=memchr(m+p,(uint8_t)x,n);
    return r?(u)(r-(m+p)):n;
}
u c_limpiar_y_buscar(ARGS,u n){
    CHECK(p,n);
    if(!n) return 0;
    memset(m+p,0,n);
    uint8_t *r=memchr(m+p,255,n);
    return r?(u)(r-(m+p)):n;
}
u c_regla(ARGS,u n){
    CHECK(p,n);
    if(n) memset(m+p,0,n);
    return n;
}
u c_puntuar(ARGS,u b,u n){
    CHECK(p,n); CHECK(b,n);
    u sum=0;
    for(u start=0;start<n;){
        u end=n-start>65536?start+65536:n;
        int32_t acc=0;
        for(u j=start;j<end;j++) acc+=(int32_t)(int8_t)m[p+j]*(int8_t)m[b+j];
        sum+=(u)acc;
        start=end;
    }
    return sum;
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
#include <arm_neon.h>
// Control adicional. La misma instrucción SDOT y cuatro acumuladores.
u c_sdot(ARGS,u b,u n){
    CHECK(p,n); CHECK(b,n);
    u total=0;
    const u full=n&~(u)63;
    for(u start=0;start<full;){
        u end=full-start>65536?start+65536:full;
        int32x4_t x0=vdupq_n_s32(0), x1=x0, x2=x0, x3=x0;
        for(u i=start;i<end;i+=64){
            const int8_t *left=(const int8_t *)(m+p+i);
            const int8_t *right=(const int8_t *)(m+b+i);
            x0=vdotq_s32(x0,vld1q_s8(left),vld1q_s8(right));
            x1=vdotq_s32(x1,vld1q_s8(left+16),vld1q_s8(right+16));
            x2=vdotq_s32(x2,vld1q_s8(left+32),vld1q_s8(right+32));
            x3=vdotq_s32(x3,vld1q_s8(left+48),vld1q_s8(right+48));
        }
        total+=(u)vaddvq_s32(vaddq_s32(vaddq_s32(x0,x1),vaddq_s32(x2,x3)));
        start=end;
    }
    for(u i=full;i<n;i++) total+=(u)((int32_t)(int8_t)m[p+i]*(int8_t)m[b+i]);
    return total;
}
#endif

u c_energia(ARGS,u n,u x){
    CHECK(p,n);
    if(n) memset(m+p,(uint8_t)x,n);
    return c_puntuar(m,size,err,p,p,n);
}

u c_energia_regla(ARGS,u n,u x){
    CHECK(p,n);
    if(n) memset(m+p,(uint8_t)x,n);
    int32_t v=(int8_t)x;
    return n*(u)(v*v);
}
