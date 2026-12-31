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
