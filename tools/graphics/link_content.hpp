// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "scene.hpp"
#include <cstdint>

namespace linkgpu {

// Two original, immutable guest scenes. Interaction only changes uniforms.
// The island uses Y for height. The illustrated lake spans a taller canvas
// than the screen, so vertical scrolling never exposes the edges.
struct Content {
    static constexpr unsigned side = 128;
    std::vector<gfx::Vertex> world, layers;
    std::vector<std::uint32_t> pixels;

private:
    using V = gfx::V4;
    static constexpr float tau = 6.28318530718f;
    std::uint32_t seed = 1069;
    float noise() {
        seed = seed * 1664525u + 1013904223u;
        return float(seed >> 8) / 16777216.f;
    }
    static V ink(unsigned rgb, float a=1.f) {
        return {float(rgb>>16)/255.f, float((rgb>>8)&255)/255.f, float(rgb&255)/255.f, a};
    }
    static V pt(float x, float y, float z=0) { return {x,y,z,0}; }
    static V tint(V c, float f) { return {c.x*f,c.y*f,c.z*f,c.w}; }
    static V sun() { return {.36f,.8f,-.48f,0}; }
    void tri(V a,V b,V c,V normal,V color) {
        a.w=0; b.w=1; c.w=.5f;
        normal.w=0;
        world.push_back({a,normal,color});world.push_back({b,normal,color});
        normal.w=1;
        world.push_back({c,normal,color});
    }
    // Irregular concentric profiles form rock strata, wave rings and grass.
    void band(float x,float z,float rx,float rz,float y,float top,
              float scale,V color,int count=12,float wobble=0) {
        auto rim=[&](float t,float h,float s) {
            float r=s*(1+wobble*(std::sin(t*3)+.4f*std::cos(t*7)));
            return pt(x+r*rx*std::cos(t),h,z+r*rz*std::sin(t));
        };
        const float slope=(1-scale)*(rx+rz)*.5f;
        const float height=top-y;
        const float length=std::sqrt(slope*slope+height*height);
        for(int k=0;k<count;k++){
            float a=tau*k/count,b=tau*(k+1)/count,mid=(a+b)*.5f;
            V n=pt(height*std::cos(mid)/length,slope/length,height*std::sin(mid)/length);
            V c=tint(color,.91f+.03f*((k*7)%5));
            if(scale==0)tri(rim(a,y,1),rim(b,y,1),pt(x,top,z),n,c);
            else gfx::Data::quad(world,rim(a,y,1),rim(b,y,1),rim(b,top,scale),rim(a,top,scale),n,c);
        }
    }
    void box(float x,float y,float z,float w,float h,float d,V color) {
        float l=x-w*.5f,r=x+w*.5f,f=z-d*.5f,b=z+d*.5f;
        V a=pt(l,y,f),u=pt(r,y,f),v=pt(r,y,b),s=pt(l,y,b);
        V A=a,U=u,B=v,S=s; A.y=U.y=B.y=S.y=y+h;
        gfx::Data::quad(world,a,u,U,A,pt(0,0,-1),color);
        gfx::Data::quad(world,u,v,B,U,pt(1,0,0),color);
        gfx::Data::quad(world,v,s,S,B,pt(0,0,1),color);
        gfx::Data::quad(world,s,a,A,S,pt(-1,0,0),color);
        gfx::Data::quad(world,A,U,B,S,pt(0,1,0),color);
    }
    void island(float x,float z,float rx,float rz) {
        auto level=[&](float lo,float hi,float y0,float y1,unsigned color) {
            band(x,z,rx*lo,rz*lo,y0,y1,hi/lo,ink(color),23,.055f);
        };
        level(1.26f,1.14f,.002f,.004f,0x4be0d7);
        level(1.14f,1.11f,.004f,.005f,0xe5ffed);
        level(1.11f,1,.005f,.019f,0xffd294);
        level(1,.93f,.019f,.065f,0x997576);
        level(.93f,.9f,.065f,.076f,0xffce89);
        level(.9f,0,.076f,.076f,0x92d280);
    }
    void pine(float x,float z,float h) {
        float base=.076f;
        band(x,z,h*.07f,h*.07f,base,base+.35f*h,.7f,ink(0xa56740),5);
        for(int j=0;j<3;j++){
            float r=h*(.24f-.046f*j);
            band(x,z,r,r,base+h*(.16f+.22f*j),base+h*(.63f+.19f*j),0,
                 ink(j==0?0x0d635e:j==1?0x139174:0x47c787),6);
        }
    }
    void cottage(float x,float z,unsigned roof) {
        const float y=.076f,f=z-.047f,b=z+.047f;
        box(x,y,z,.106f,.075f,.086f,ink(0xffedc4));
        for(int sideSign:{-1,1}){
            float u=x+sideSign*.062f;
            gfx::Data::quad(world,pt(u,.144f,f),pt(u,.144f,b),pt(x,.2f,b),pt(x,.2f,f),
                            pt(sideSign*.66f,.75f),ink(roof));
            tri(pt(x-.056f,.15f,z+sideSign*.043f),pt(x+.056f,.15f,z+sideSign*.043f),
                pt(x,.2f,z+sideSign*.043f),pt(0,0,float(sideSign)),ink(0xffe2ac));
            box(x+sideSign*.032f,.101f,z-.044f,.017f,.024f,.004f,ink(0x174562));
        }
        box(x,y,z-.044f,.022f,.049f,.005f,ink(0x195b70));
        box(x+.035f,.16f,z+.024f,.015f,.054f,.017f,ink(0xb87964));
    }
    void beacon(float x,float z) {
        for(int j=0;j<5;j++){
            float y=.076f+.053f*j, r=.059f-.004f*j;
            band(x,z,r,r,y,y+.053f,(r-.004f)/r,ink(j%2?0xff4327:0xfff3d4));
        }
        box(x,.076f,z-.053f,.024f,.05f,.012f,ink(0x193445));
        band(x,z,.061f,.061f,.341f,.357f,1,ink(0x183c55));
        band(x,z,.061f,.061f,.357f,.357f,0,ink(0xffcf83));
        band(x,z,.034f,.034f,.357f,.414f,1,tint(ink(0xffc345),1.45f));
        for(unsigned i=0;i<6;i++){
            float t=tau*i/6;
            box(x+.036f*std::cos(t),.357f,z+.036f*std::sin(t),.005f,.057f,.005f,ink(0x254664));
        }
        band(x,z,.051f,.051f,.414f,.456f,0,ink(0xff4428));
        band(x,z,.006f,.006f,.452f,.482f,.75f,ink(0xffc181),6);
    }
    void sailboat(float x,float z,float size,unsigned color) {
        band(x,z,.057f*size,.022f*size,0,.022f*size,1.17f,ink(0xe27042),8);
        band(x,z,.06669f*size,.02574f*size,.022f*size,.022f*size,0,ink(0xffdfa7),8);
        box(x,.022f*size,z,.004f,.105f*size,.004f,ink(0x412d42));
        tri(pt(x-.056f*size,.032f*size,z),pt(x-.004f,.032f*size,z),pt(x-.004f,.121f*size,z),sun(),ink(0xfff7dc));
        tri(pt(x+.004f,.044f*size,z),pt(x+.054f*size,.044f*size,z),pt(x+.004f,.111f*size,z),sun(),ink(color));
    }
    void harbor() {
        band(0,0,.707f,.707f,-.044f,0,1,ink(0x124b68),48);
        band(0,0,.707f,.707f,0,0,.97f,ink(0x41c1d0),48);
        band(0,0,.68579f,.68579f,0,0,0,ink(0x188db3),48);
        for(int i=0;i<350;i++){
            float x=noise()*1.32f-.66f,z=noise()*1.32f-.66f;
            if(x*x+z*z<.445f) {
                float d=.007f+noise()*.034f;
                tri(pt(x-d,.001f,z),pt(x+d,.001f,z),pt(x,.001f,z+.004f),
                    pt(0,1),ink(i%7?0x43b7cb:0xacfffb));
            }
        }
        island(-.18f,.055f,.312f,.367f);
        island(.36f,.08f,.157f,.177f);
        for(int i=0;i<3;i++){
            float x=-.349f+.147f*i,z=.181f+.03f*(i%2),h=i==1?.34f:.25f;
            band(x,z,.131f,.139f,.076f,h,.26f,ink(0x628ba0),8,.09f);
            band(x,z,.131f*.26f,.139f*.26f,h,h+.059f,0,ink(0xf2ffff),8,.09f);
        }
        for(int i=0;i<35;i++){
            float a=tau*noise();
            float x=-.18f+.243f*std::cos(a),z=.055f+.266f*std::sin(a);
            if(z<-.055f&&x>-.375f)continue;
            if(z>.078f&&z<.26f&&x>-.395f)continue;
            pine(x,z,.073f+noise()*.098f);
        }
        for(int i=0;i<8;i++)pine(-.38f+i*.054f,.041f+noise()*.024f,.08f+noise()*.078f);
        cottage(-.285f,-.053f,0xf45730);cottage(-.145f,-.102f,0xff7f31);
        cottage(-.017f,-.033f,0xec4b43);
        beacon(.36f,.08f);
        pine(.264f,.091f,.137f);pine(.441f,.147f,.091f);
        for(int i=0;i<13;i++){
            float z=-.18f-i*.0175f;
            box(-.145f,.07f,z,.078f,.009f,.016f,ink(i%2?0xe7a568:0xf3bf89));
            if(i%4==0)for(float x:{-.18f,-.11f})box(x,0,z,.008f,.095f,.008f,ink(0x663b2d));
        }
        sailboat(-.042f,-.378f,.91f,0xff5931);sailboat(.255f,-.275f,1.14f,0xffc841);
        sailboat(.161f,.343f,.68f,0xee475f);
    }

    void paint(float x0,float y0,float x1,float y1,float x2,float y2,V c){
        tri2(pt(x0,y0),pt(x1,y1),pt(x2,y2),c);
    }
    void tri2(V a,V b,V c,V color){
        layers.push_back({a,pt(0,0),color}); b.w=1;
        layers.push_back({b,pt(0,0),color}); c.w=.5f;
        layers.push_back({c,{0,0,0,1},color});
    }
    void gradient(float top,float bottom,unsigned high,unsigned low) {
        auto h=ink(high),l=ink(low);
        auto v=[&](float x,float y,V c){layers.push_back({pt(x,y),pt(0,0),c});};
        v(-1,top,h);v(1,top,h);v(1,bottom,l);
        v(1,bottom,l);v(-1,bottom,l);v(-1,top,h);
    }
    void circle(float x,float y,float radius,V c){
        for(int i=0;i<40;i++){
            float a=tau*i/40,b=tau*(i+1)/40;
            paint(x,y,x+.5625f*radius*std::cos(a),y+radius*std::sin(a),
                  x+.5625f*radius*std::cos(b),y+radius*std::sin(b),c);
        }
    }
    void silhouette(float x,float y,float h,V c){
        for(int i=0;i<4;i++){
            float b=y+i*h*.195f,r=h*(.134f-.021f*i);
            paint(x-r,b,x+r,b,x,b+h*.42f,c);
        }
    }
    void sunset(){
        gradient(1.7f,.44f,0x141f4d,0xc26881);
        gradient(.44f,-.122f,0xc26881,0xffc67c);
        for(int i=0;i<110;i++){
            float x=noise()*2-1,y=.6f+noise(),h=noise()*.004f+.002f,w=.5625f*h;
            gfx::Data::quad(layers,pt(x-w,y),pt(x,y+h),pt(x+w,y),pt(x,y-h),pt(0,0),ink(0xfff8c1,.7f));
        }
        for(int i=4;i>=1;i--)circle(.28f,.272f,.152f+.062f*i,ink(0xffca84,.09f));
        circle(.28f,.272f,.152f,ink(0xfff1bd));
        for(int i=0;i<11;i++){
            float x=noise()*1.9f-.95f,y=.1f+noise()*.57f;
            paint(x-.165f,y,x+.19f,y,x+.05f,y+.022f,ink(0xffd994,.32f));
        }
        for(int i=0;i<16;i++){
            float x=-1.15f+i*.15f;
            float y=.14f+.09f*noise()+.29f*std::abs(x-.27f);
            paint(x-.34f,-.125f,x+.34f,-.125f,x,y,ink(0x956583));
            paint(x+.01f,-.125f,x+.34f,-.125f,x,y,ink(0x715783));
            float s=.34f*.2f,h=(y+.125f)*.2f;
            paint(x-s,y-h,x+s,y-h,x,y,ink(0xfeb392));
            paint(x-s,y-h,x+.03f,y-h,x-.018f,y-h*1.48f,ink(0xfeb392));
        }
        for(int i=0;i<32;i++){
            float x=-1.1f+i*.068f,y=.27f*std::abs(x-.21f)+noise()*.07f-.088f;
            paint(x-.19f,-.124f,x+.19f,-.124f,x,y,ink(0x483e67));
            silhouette(x,y-.075f,.135f,ink(0x483e67));
        }
        gradient(-.121f,-1.7f,0xf59c78,0x182951);
        for(int i=0;i<260;i++){
            float d=noise()*1.51f,x=2*noise()-1,len=.015f+noise()*(.08f+d*.12f);
            paint(x-len,-.13f-d,x+len,-.13f-d,x,-.135f-d-d*.01f,ink(0x29436e,.29f));
        }
        for(int i=0;i<82;i++){
            float d=noise()*.86f,x=.28f+(noise()-.5f)*(.045f+d*.23f);
            float len=.018f+noise()*.087f;
            paint(x-len,-.13f-d,x+len,-.13f-d,x,-.142f-d,ink(0xffe9ad,.55f*(1-d)));
        }
        for(float s:{-1.f,1.f}) {
            V c=ink(0x182440);
            paint(s,-.185f,s*.33f,-1.7f,s,-1.7f,c);
            for(int i=0;i<26;i++){
                float t=noise(),x=s*(.36f+t*.67f),y=-1.6f+1.35f*t;
                silhouette(x,y-.16f,.22f+t*(noise()*.55f+.24f),c);
            }
        }
    }
public:
    Content():pixels(side*side){
        for(auto& p:pixels){
            std::uint32_t v=244+unsigned(noise()*12);
            p=0xff000000u|v*0x010101u;
        }
        harbor();
        sunset();
    }
};
} // namespace linkgpu
