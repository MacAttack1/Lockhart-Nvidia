// Unit test for shims/lh_d3d12_xs/vsh.h. The bytes below were written by VIctory's own
// encoder (crates/victory-gpu/src/shader_cache.rs encode(), compiled standalone) for a
// hand-made HostShader, so this checks the C++ decoder against the real format.
//   clang++ -std=c++17 tools/test_vsh.cpp -o /tmp/tv && /tmp/tv
#include "../shims/lh_d3d12_xs/vsh.h"
#include <cstdio>
#define C(x) do{ if(!(x)){printf("FAIL %s\n",#x); bad++;} }while(0)
int main(){ int bad=0;
 static const uint8_t kSample[] = {86,83,72,49,5,0,0,0,7,0,0,0,68,88,66,67,120,121,122,2,0,0,0,3,0,0,0,2,0,0,0,2,0,0,0,1,0,0,0,7,0,0,0,0,0,0,0,6,1,0,0,0,0,0,0,1,0,0,0,1,0,0,0,2,0,0,0,3,0,0,0,4,0,0,0,1,0,0,0,85,0,0,0,1,0,0,0,3,0,0,0,5,0,0,0,0,0,160,193,8,0,0,0,4,0,0,0,1,0,0,0,0,0,0,63,0,0,80,65,1,0,0,0,1,2,0,0,0,2,254,1,0,0,0,253,1,0,0,0,4,0,0,0,5,0,0,0,6,0,0,0,16,0,0,0,2,0,0,0};
 std::vector<uint8_t> b(kSample, kSample + sizeof(kSample));
 lh::vsh::HostShader s; C(lh::vsh::decode(b.data(),b.size(),&s));
 C(s.stage==lh::vsh::Ps); C(s.dxil.size()==7 && s.dxil[0]=='D');
 C(s.userData.size()==2); C(s.userData[0].index==3&&s.userData[0].slot==2&&s.userData[0].root==lh::vsh::Table&&s.userData[0].dword==1);
 C(s.userData[1].root==6+0x100); C(s.user_data_dwords()==8);
 C(s.samplers.size()==1&&s.samplers[0][3]==4);
 C(s.staticSamplers.size()==1); auto&t=s.staticSamplers[0];
 C(t.filter==0x55&&t.address[2]==5&&t.mipLodBias==-20.0f&&t.maxAnisotropy==8&&t.comparison==4&&t.border==1&&t.minLod==0.5f&&t.maxLod==13.0f);
 C(t.host_bias()==-16.0f); C(t.host_filter(false)==0x55);
 C(s.rootCbvs==std::vector<uint8_t>{1}); C((s.rootSrvs==std::vector<uint8_t>{2,254})); C(s.rootUavs==std::vector<uint8_t>{253});
 C(s.rootIndexedViews.size()==1&&s.rootIndexedViews[0].tableSlot==4&&s.rootIndexedViews[0].constantSlot==5&&s.rootIndexedViews[0].constantDword==6&&s.rootIndexedViews[0].byteOffset==16&&s.rootIndexedViews[0].shift==2);
 C(!s.hasRayQueries);
 for(size_t cut=0;cut<b.size();cut++){ lh::vsh::HostShader x; if(lh::vsh::decode(b.data(),cut,&x)){printf("FAIL truncated %zu accepted\n",cut);bad++;break;} }
 uint8_t c[32]={'D','X','B','C',0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
 C(lh::vsh::file_name(c,true)=="000102030405060708090a0b0c0d0e0f_masked.vsh");
 printf(bad?"%d failures\n":"vsh decode: all passed\n",bad); return bad; }
