#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Generate assets/portal_ui.html.gz (< 12 KB responsive mobile file manager, OTA & webclip UI)."""

from __future__ import annotations

import gzip
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "assets" / "portal_ui.html.gz"

PORTAL_HTML = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>小纸 Pico · 墨简 (PicoPure) 无线传书</title>
<style>
:root{--bg:#f6f5f1;--card:#fff;--ink:#181818;--sub:#666;--bd:#d8d5cc}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,BlinkMacSystemFont,"PingFang SC",sans-serif;background:var(--bg);color:var(--ink);padding:14px;max-width:680px;margin:0 auto;line-height:1.5}
header{border-bottom:2px solid var(--ink);padding-bottom:10px;margin-bottom:14px;display:flex;justify-content:space-between;align-items:baseline;gap:8px}
h1{font-size:18px}
.sub{font-size:12px;color:var(--sub)}
.tabs{display:grid;grid-template-columns:repeat(5,1fr);gap:6px;margin-bottom:12px}
@media(max-width:460px){.tabs{gap:4px}.tabs button{padding:7px 2px;font-size:12px}}
.wp-prev{display:none;text-align:center;margin-bottom:12px}
.wp-prev img{max-width:100%;max-height:360px;border:1.5px solid var(--ink);border-radius:5px;background:#fff;margin-top:8px}
button,.btn{border:1.5px solid var(--ink);background:var(--card);color:var(--ink);padding:8px 10px;border-radius:5px;font-size:13px;font-weight:600;cursor:pointer;text-align:center;text-decoration:none}
button.on{background:var(--ink);color:#fff}
.card{background:var(--card);border:1px solid var(--bd);border-radius:7px;padding:12px;margin-bottom:12px}
.toolbar{display:flex;gap:8px;flex-wrap:wrap;margin-bottom:10px;align-items:center}
.path{font-family:monospace;font-size:12.5px;color:var(--sub);word-break:break-all;flex:1}
.row{display:flex;justify-content:space-between;align-items:center;padding:9px 4px;border-bottom:1px solid #eceae3;gap:8px}
.row:last-child{border-bottom:none}
.name{font-size:14px;word-break:break-all;cursor:pointer;flex:1}
.meta{font-size:11.5px;color:var(--sub);white-space:nowrap}
.acts button{padding:4px 7px;font-size:11.5px;margin-left:4px}
.prog{height:6px;background:#e5e3dc;border-radius:3px;overflow:hidden;margin-top:8px;display:none}
.prog div{height:100%;background:var(--ink);width:0%;transition:width .15s}
input[type=text],input[type=password],textarea{border:1px solid var(--bd);padding:8px 10px;border-radius:5px;font-size:13.5px;width:100%;margin-bottom:8px;font-family:inherit}
textarea{min-height:92px;resize:vertical}
pre{background:#f2f1ec;padding:10px;border-radius:5px;font-size:12.5px;white-space:pre-wrap;max-height:240px;overflow:auto;margin-top:8px}
.pinbar{display:none;background:#181818;color:#fff;border-radius:7px;padding:10px 12px;margin-bottom:12px}
.pinbar input{margin-bottom:0;width:140px;background:#fff;color:#181818}
.pinbar .toolbar{margin-bottom:0}
</style>
</head>
<body>
<header>
  <h1>墨简 (PicoPure) · 无线传书</h1>
  <span class="sub" id="freeInfo">连接中...</span>
</header>

<div class="pinbar" id="pinBar">
  <div class="toolbar">
    <span style="font-size:13px;font-weight:600;flex:1">🔒 设备已开启 6 位配对码保护</span>
    <input type="text" id="pinIn" maxlength="6" inputmode="numeric" placeholder="6位数字码">
    <button onclick="verifyPin()">验证</button>
  </div>
  <div class="sub" id="pinMsg" style="color:#ddd;margin-top:4px">请输入小纸 Pico 屏幕上显示的 6 位随机配对码</div>
</div>

<div class="tabs">
  <button class="on" onclick="switchRoot('/Books',this)">📚 书籍</button>
  <button onclick="switchRoot('/Fonts',this)">🔤 字体</button>
  <button onclick="switchRoot('/Dicts',this)">📖 词典</button>
  <button onclick="switchRoot('/wallpapers',this)">🖼 壁纸</button>
  <button onclick="showPanel('more',this)">🛠 工具</button>
</div>

<div id="filesPanel">
  <div class="card">
    <div class="toolbar">
      <span class="path" id="curDir">/Books</span>
      <button id="btnUp" onclick="goUp()">⬆ 上级</button>
      <button id="btnMkdir" onclick="mkDir()">+ 新建文件夹</button>
      <label class="btn" style="background:#181818;color:#fff">
        <span id="upBtnText">📤 上传文件</span><input type="file" id="fileIn" multiple hidden onchange="uploadFiles(this.files)">
      </label>
    </div>
    <div class="sub" id="upStatus">支持 TXT/EPUB/MD/MOBI/AZW/FB2/CBZ/HTML/RTF 电子书，可建子文件夹分类管理（顶部可切换字体、词典与锁屏壁纸）</div>
    <div class="prog" id="progBox"><div id="progBar"></div></div>
  </div>
  <div class="card wp-prev" id="wpPrev">
    <div style="display:flex;justify-content:space-between;align-items:center;gap:8px">
      <strong id="wpPrevName" style="font-size:13px;word-break:break-all">壁纸预览</strong>
      <button onclick="closePreview()" style="padding:4px 8px;font-size:12px">关闭</button>
    </div>
    <img id="wpPrevImg" alt="壁纸预览">
  </div>
  <div class="card" id="listBox">加载目录中...</div>
</div>

<div id="morePanel" style="display:none">
  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:6px">
      <strong>✂️ 轻量网页剪藏存书（直存 /Books）</strong>
      <button onclick="copyBookmarklet()" style="padding:4px 9px;font-size:12px">📋 复制浏览器书签代码</button>
    </div>
    <div class="sub" style="margin-bottom:8px">粘贴长文一键存为电子书，或把书签代码添加到手机/电脑浏览器书签栏，在任意网页点击即可投递到小纸 Pico。</div>
    <input type="text" id="clipTitle" maxlength="96" placeholder="文章标题（可留空自动命名）">
    <textarea id="clipText" placeholder="粘贴文章正文（上限 256 KB）..."></textarea>
    <button class="on" style="width:100%" onclick="sendWebClip()">保存为电子书 (.txt)</button>
    <div class="sub" id="clipMsg" style="margin-top:6px"></div>
  </div>

  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:6px">
      <strong>🚀 局域网无线固件升级 (OTA)</strong>
      <span class="sub">需电量 ≥ 30% 或充电中</span>
    </div>
    <div class="sub" style="margin-bottom:8px">选择单槽应用固件（<code>pico-os-app.bin</code> / <code>update.bin</code>），流式写入备用分区并支持端到端 SHA-256 校验与自动回滚保护。</div>
    <input type="file" id="otaFile" accept=".bin" style="margin-bottom:8px;font-size:13px">
    <input type="text" id="otaSha" maxlength="64" placeholder="可选：64 位 SHA-256 校验值（支持 HTTPS 时自动计算）">
    <button class="on" style="width:100%" onclick="uploadOta()">开始无线升级固件</button>
    <div class="prog" id="otaProgBox"><div id="otaProgBar"></div></div>
    <div class="sub" id="otaMsg" style="margin-top:6px"></div>
  </div>

  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:6px">
      <strong>📊 ORD-1 开放阅读数据 (/ReadingData)</strong>
      <div>
        <a class="btn" href="/api/reading_data?file=progress.tsv" download="progress.tsv">进度表 .tsv</a>
        <a class="btn" href="/api/reading_data?file=daily_stats.tsv" download="daily_stats.tsv">热力统计 .tsv</a>
        <a class="btn" href="/api/reading_data?file=excerpts.jsonl" download="excerpts.jsonl">金句 .jsonl</a>
      </div>
    </div>
    <div class="sub" style="margin-top:6px">遵循跨固件开放规范 ORD-1 保存于 TF 卡 /ReadingData 目录。</div>
  </div>

  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center">
      <strong>📄 读书摘录.md</strong>
      <a class="btn" href="/api/clippings?download=1" download="读书摘录.md">下载 .md</a>
    </div>
    <pre id="clipBox">加载中...</pre>
  </div>

  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center;gap:8px;margin-bottom:8px">
      <strong>📶 多 Wi-Fi 自动连接（仅 2.4 GHz）</strong>
      <span class="sub" id="wifiModeBadge">读取中...</span>
    </div>
    <div class="sub" style="margin-bottom:8px">最多保存 10 组 Wi-Fi，硬件密钥 AES-256-GCM 加密备份至 TF 卡 /.picopure/wifi.enc（绝不回显密码）。支持 <code>http://picopure.local</code> 局域网访问。</div>

    <div style="margin-bottom:10px">
      <div class="sub" style="font-weight:600;margin-bottom:4px">已保存 Wi-Fi 列表</div>
      <div id="wifiSavedBox" class="sub">加载中...</div>
    </div>

    <div style="border-top:1px solid #eceae3;padding-top:10px;margin-bottom:10px">
      <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:6px">
        <span class="sub" style="font-weight:600">附近可用 2.4 GHz Wi-Fi（点选填入）</span>
        <button id="scanBtn" onclick="loadWifiScan(true)" style="padding:4px 9px;font-size:12px">🔍 重新扫描 2.4G</button>
      </div>
      <div id="wifiScanBox" class="sub">加载扫描缓存...</div>
    </div>

    <div style="border-top:1px solid #eceae3;padding-top:10px">
      <input type="text" id="ssid" maxlength="32" placeholder="2.4 GHz Wi-Fi 名称 (SSID)">
      <input type="password" id="pwd" maxlength="64" placeholder="Wi-Fi 密码（开放网络可留空）">
      <button class="on" style="width:100%" onclick="saveWifi()">保存凭证至设备（不中断当前传书）</button>
      <div class="sub" id="wifiMsg" style="margin-top:6px"></div>
    </div>
  </div>
</div>

<script>
let cur='/Books',rootDir='/Books',pinRequired=false,pinCode=sessionStorage.getItem('pp_pin')||'',clockSynced=false;
function authHdrs(extra){const h=Object.assign({'X-Pico-Portal':'1'},extra||{});if(pinCode)h['X-Pico-Pin']=pinCode;return h;}
function showPinBar(msg){document.getElementById('pinBar').style.display='block';if(msg)document.getElementById('pinMsg').textContent=msg;}
async function verifyPin(){
  const v=document.getElementById('pinIn').value.trim();
  if(!/^\\d{6}$/.test(v)){showPinBar('请输入 6 位数字配对码');return;}
  const r=await fetch('/api/auth',{method:'POST',headers:{'X-Pico-Portal':'1','X-Pico-Pin':v}});
  const d=await r.json().catch(()=>({}));
  if(r.ok&&d.ok){
    pinCode=v;sessionStorage.setItem('pp_pin',v);document.getElementById('pinBar').style.display='none';
    syncTimeOnce().finally(()=>{loadList();if(document.getElementById('morePanel').style.display!=='none'){loadClippings();loadWifiList();loadWifiScan(false);}});
  }else{showPinBar(d.error||'配对码校验失败');}
}
async function syncTimeOnce(){
  if(pinRequired&&!pinCode)return;
  try{
    const now=Math.floor(Date.now()/1000);
    const tz=-new Date().getTimezoneOffset();
    const r=await fetch('/api/time',{method:'POST',headers:authHdrs({'Content-Type':'application/json'}),body:JSON.stringify({unix_sec:now,tz_offset_min:tz})});
    if(r.ok){const d=await r.json().catch(()=>({}));if(d.ok)clockSynced=true;}
  }catch(e){}
}
function fmtSize(b){if(b<1024)return b+' B';if(b<1048576)return(b/1024).toFixed(1)+' KB';return(b/1048576).toFixed(2)+' MB';}
const TAB_HINTS={
  '/Books':'支持 TXT/EPUB/MD/MOBI/AZW/FB2/CBZ/HTML/RTF 电子书，可建子文件夹分类管理',
  '/Fonts':'支持 TTF / OTF / TTC 原生字体（上传自动校验，不支持 WOFF）',
  '/Dicts':'支持 .pdict 与 StarDict (.ifo/.idx[.gz]/.dict[.dz]，支持子目录) 离线词典',
  '/wallpapers':'支持 JPG / PNG / BMP 锁屏壁纸（≤1.5 MB，大图及 WebP/HEIC 自动压缩转为 JPG）。上传后在设备「设置 → 5. 休眠锁屏画面」选「卡内壁纸轮播」。'
};
function isWpTab(){return rootDir==='/wallpapers';}
function isWpExt(n){return /\\.(jpe?g|png|bmp)$/i.test(n||'');}
function closePreview(){document.getElementById('wpPrev').style.display='none';document.getElementById('wpPrevImg').removeAttribute('src');}
let curItems=[];
function previewWp(relPath,dispName){
  document.getElementById('wpPrevName').textContent='🖼 '+(dispName||relPath);
  document.getElementById('wpPrevImg').src='/api/wallpaper?name='+encodeURIComponent(relPath)+'&_='+Date.now();
  document.getElementById('wpPrev').style.display='block';
}
function setTab(btn){document.querySelectorAll('.tabs button').forEach(x=>x.classList.remove('on'));btn.classList.add('on');}
function switchRoot(r,btn){
  setTab(btn);rootDir=r;cur=r;closePreview();
  const wp=isWpTab();
  document.getElementById('btnUp').style.display=wp?'none':'';
  document.getElementById('btnMkdir').style.display=wp?'none':'';
  document.getElementById('fileIn').accept=wp?'image/*':'';
  document.getElementById('upBtnText').textContent=wp?'🖼 上传壁纸':'📤 上传文件';
  document.getElementById('upStatus').textContent=TAB_HINTS[r]||TAB_HINTS['/Books'];
  document.getElementById('filesPanel').style.display='';
  document.getElementById('morePanel').style.display='none';
  loadList();
}
function showPanel(p,btn){setTab(btn);closePreview();document.getElementById('filesPanel').style.display='none';document.getElementById('morePanel').style.display='';loadClippings();loadWifiList();loadWifiScan(false);}
async function loadList(){
  document.getElementById('curDir').textContent=cur;
  document.getElementById('btnUp').style.display=(isWpTab()&&cur===rootDir)?'none':'';
  const r=await fetch('/api/list?dir='+encodeURIComponent(cur),{headers:authHdrs()});
  const d=await r.json().catch(()=>({}));
  if(r.status===401||r.status===429){
    pinRequired=true;showPinBar(d.error||'请输入 6 位配对码后访问');
    document.getElementById('listBox').textContent='请先验证上方 6 位配对码';
    return;
  }
  pinRequired=!!d.pin_required;
  if(pinRequired&&!pinCode)showPinBar();
  if(d.free_mb!==undefined)document.getElementById('freeInfo').textContent='剩余 '+d.free_mb+' MB'+(clockSynced?' · 时钟已同步':'');
  curItems=d.items||[];
  const box=document.getElementById('listBox');
  box.textContent='';
  if(!curItems.length){
    const empty=document.createElement('div');empty.className='sub';
    empty.textContent=isWpTab()?'暂无锁屏壁纸，点击右上角「上传壁纸」选择手机相册图片':'当前目录为空，点击右上角上传文件';
    box.appendChild(empty);return;
  }
  const wp=isWpTab();
  curItems.forEach(it=>{
    const p=(cur==='/'?'':cur)+'/'+it.name;
    const canPrev=wp&&!it.is_dir&&isWpExt(it.name);
    const wpRel=p.replace(/^\\/wallpapers\\//,'');
    const icon=it.is_dir?'📁':(canPrev?'🖼':'📄');
    const row=document.createElement('div');row.className='row';
    const nameEl=document.createElement('div');nameEl.className='name';nameEl.textContent=icon+' '+it.name;
    if(it.is_dir)nameEl.addEventListener('click',()=>enterDir(p));
    else if(canPrev)nameEl.addEventListener('click',()=>previewWp(wpRel,it.name));
    const metaEl=document.createElement('div');metaEl.className='meta';metaEl.textContent=it.is_dir?'目录':fmtSize(it.size);
    const acts=document.createElement('div');acts.className='acts';
    if(canPrev){const pb=document.createElement('button');pb.textContent='预览';pb.addEventListener('click',()=>previewWp(wpRel,it.name));acts.appendChild(pb);}
    const rb=document.createElement('button');rb.textContent='改名';rb.addEventListener('click',()=>renItem(p,it.name));acts.appendChild(rb);
    const db=document.createElement('button');db.textContent='删除';db.addEventListener('click',()=>delItem(p));acts.appendChild(db);
    row.append(nameEl,metaEl,acts);
    box.appendChild(row);
  });
}
function esc(s){return s.replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function enterDir(p){cur=p;loadList();}
function goUp(){if(cur===rootDir||cur.length<=1)return;const i=cur.lastIndexOf('/');cur=i<=0?rootDir:cur.slice(0,i);loadList();}
async function postJson(url,obj){
  const r=await fetch(url,{method:'POST',headers:authHdrs({'Content-Type':'application/json'}),body:JSON.stringify(obj)});
  if(r.status===401||r.status===429){const d=await r.json().catch(()=>({}));showPinBar(d.error||'需要配对码');}
  return r;
}
async function mkDir(){const n=prompt('新建文件夹名称：');if(!n)return;await postJson('/api/mkdir',{dir:cur,name:n});loadList();}
async function renItem(p,old){
  const n=prompt('修改名称为：',old);if(!n||n===old)return;
  const r=await postJson('/api/rename',{path:p,new_name:n});
  if(!r.ok){const d=await r.json().catch(()=>({}));alert(d.error||'改名失败');}
  loadList();
}
async function delItem(p){if(!confirm('确定删除 '+p+' 吗？'))return;closePreview();await postJson('/api/delete',{path:p});loadList();}
async function isProgressiveJpeg(f){
  if(!/\\.jpe?g$/i.test(f.name||''))return false;
  try{
    const u=new Uint8Array(await f.slice(0,131072).arrayBuffer());
    if(u.length<4||u[0]!==0xFF||u[1]!==0xD8)return false;
    let i=2;
    while(i+3<u.length){
      while(i<u.length&&u[i]!==0xFF)i++;
      while(i<u.length&&u[i]===0xFF)i++;
      if(i>=u.length)break;
      const m=u[i++];
      if(m===0xD9||m===0xDA)break;
      if(m===0x00||(m>=0xD0&&m<=0xD7))continue;
      if(m===0xC2)return true;
      if(m===0xC0)return false;
      if(i+2>u.length)break;
      const len=(u[i]<<8)|u[i+1];
      if(len<2)break;
      i+=len;
    }
  }catch(e){}
  return false;
}
async function prepareWallpaper(f){
  const progJpg=await isProgressiveJpeg(f);
  return new Promise(res=>{
    const url=URL.createObjectURL(f);
    const img=new Image();
    img.onload=()=>{
      const w=img.naturalWidth||0,h=img.naturalHeight||0;
      const keep=isWpExt(f.name)&&!progJpg&&f.size<=1500000&&Math.max(w,h)<=1600;
      if(keep||!w||!h){URL.revokeObjectURL(url);res({blob:f,name:f.name});return;}
      const maxEdge=1216,scale=Math.min(1,maxEdge/Math.max(w,h));
      const tw=Math.max(1,Math.round(w*scale)),th=Math.max(1,Math.round(h*scale));
      const cv=document.createElement('canvas');cv.width=tw;cv.height=th;
      const ctx=cv.getContext('2d');ctx.fillStyle='#fff';ctx.fillRect(0,0,tw,th);ctx.drawImage(img,0,0,tw,th);
      URL.revokeObjectURL(url);
      const base=f.name.replace(/\\.[^.]+$/,'')||'wallpaper';
      const outName=base+'.jpg';
      const emit=q=>cv.toBlob(b=>{
        if(b&&b.size>1450000&&q>0.45){emit(+(q-0.16).toFixed(2));return;}
        res(b?{blob:b,name:outName}:{blob:f,name:f.name});
      },'image/jpeg',q);
      emit(0.88);
    };
    img.onerror=()=>{URL.revokeObjectURL(url);res({blob:f,name:f.name});};
    img.src=url;
  });
}
function uploadOne(blob,name,overwrite,bar){
  return new Promise((res,rej)=>{
    const x=new XMLHttpRequest();
    x.open('POST',`/api/upload?dir=${encodeURIComponent(cur)}&name=${encodeURIComponent(name)}${overwrite?'&overwrite=1':''}`);
    x.setRequestHeader('X-Pico-Portal','1');
    if(pinCode)x.setRequestHeader('X-Pico-Pin',pinCode);
    x.upload.onprogress=e=>{if(e.lengthComputable)bar.style.width=Math.round(e.loaded*100/e.total)+'%';};
    x.onload=()=>res({status:x.status,text:x.responseText});
    x.onerror=()=>rej('网络中断');
    x.send(blob);
  });
}
async function uploadFiles(files){
  if(!files.length)return;
  const pb=document.getElementById('progBox'),bar=document.getElementById('progBar'),st=document.getElementById('upStatus');
  if(pinRequired&&!pinCode){showPinBar('请先输入设备屏幕显示的 6 位配对码');st.textContent='✗ 请先验证 6 位配对码';document.getElementById('fileIn').value='';return;}
  pb.style.display='block';
  let okCnt=0,skipCnt=0;
  for(let i=0;i<files.length;i++){
    const raw=files[i];
    bar.style.width='0%';
    let payload={blob:raw,name:raw.name};
    if(isWpTab()){
      st.textContent=`正在优化壁纸 (${i+1}/${files.length}): ${raw.name}`;
      payload=await prepareWallpaper(raw);
    }
    let preOverwrite=false;
    if(curItems.some(it=>!it.is_dir&&it.name===payload.name)){
      if(!confirm(`《${payload.name}》已存在，是否覆盖原文件？`)){skipCnt++;continue;}
      preOverwrite=true;
    }
    st.textContent=`正在上传 (${i+1}/${files.length}): ${payload.name}`;
    try{
      let resp=await uploadOne(payload.blob,payload.name,preOverwrite,bar);
      if(resp.status===409){
        if(confirm(`《${payload.name}》已存在，是否覆盖原文件？`)){
          resp=await uploadOne(payload.blob,payload.name,true,bar);
        }else{skipCnt++;continue;}
      }
      if(resp.status===401||resp.status===429){
        const d=JSON.parse(resp.text||'{}');showPinBar(d.error||'需要配对码');st.textContent='✗ '+(d.error||'请先验证 6 位配对码');break;
      }
      if(resp.status>=300){
        let err=resp.text;try{err=JSON.parse(resp.text).error||err;}catch(e){}
        st.textContent='✗ 上传失败：'+err;break;
      }
      okCnt++;
    }catch(e){st.textContent='✗ 上传中断：'+e;break;}
  }
  if(okCnt>0||skipCnt>0)st.textContent=`✓ 完成 ${okCnt} 个`+(skipCnt?`，跳过 ${skipCnt} 个`:'');
  setTimeout(()=>{pb.style.display='none';bar.style.width='0%';},1400);
  document.getElementById('fileIn').value='';
  loadList();
}
async function sendWebClip(){
  const title=document.getElementById('clipTitle').value.trim(),text=document.getElementById('clipText').value.trim();
  const msg=document.getElementById('clipMsg');
  if(!text){msg.textContent='请粘贴文章正文';return;}
  msg.textContent='正在保存...';
  const r=await postJson('/api/webclip',{title,url:'',text});
  const d=await r.json().catch(()=>({}));
  if(r.ok&&d.ok){
    document.getElementById('clipTitle').value='';document.getElementById('clipText').value='';
    msg.textContent='✓ 已保存至 /Books/'+d.file;
  }else{msg.textContent='✗ '+(d.error||'剪藏保存失败');}
}
function copyBookmarklet(){
  const endpoint=location.origin+'/api/webclip'+(pinCode?('?pin='+encodeURIComponent(pinCode)):'');
  const code=`javascript:(function(){var t=window.getSelection().toString().trim()||document.body.innerText.trim();if(!t){alert('未提取到正文');return;}var enc=0,cut=0;for(var c of t){var b=encodeURIComponent(c).length;if(enc+b>235000)break;enc+=b;cut+=c.length;}var f=document.createElement('form');f.method='POST';f.action='${endpoint}';f.target='_blank';[['title',document.title],['url',location.href],['text',t.slice(0,cut)]].forEach(function(kv){var i=document.createElement('input');i.type='hidden';i.name=kv[0];i.value=kv[1];f.appendChild(i);});document.body.appendChild(f);f.submit();f.remove();})();`;
  const fb=()=>prompt('复制以下书签代码并粘贴为浏览器书签网址：',code);
  if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(code).then(()=>{document.getElementById('clipMsg').textContent='✓ 已复制书签代码，新建浏览器书签并粘贴为网址即可使用';}).catch(fb);}
  else{fb();}
}
async function uploadOta(){
  const inp=document.getElementById('otaFile'),msg=document.getElementById('otaMsg');
  const pb=document.getElementById('otaProgBox'),bar=document.getElementById('otaProgBar');
  if(!inp.files||!inp.files.length){msg.textContent='请先选择固件 .bin 文件';return;}
  const f=inp.files[0];
  let sha=document.getElementById('otaSha').value.trim().toLowerCase();
  if(!sha&&window.crypto&&crypto.subtle){
    try{
      msg.textContent='正在计算 SHA-256...';
      const ab=await f.arrayBuffer();
      const dig=await crypto.subtle.digest('SHA-256',ab);
      sha=Array.from(new Uint8Array(dig)).map(b=>b.toString(16).padStart(2,'0')).join('');
      document.getElementById('otaSha').value=sha;
    }catch(e){}
  }
  if(!confirm(`确认上传《${f.name}》(${fmtSize(f.size)}) 并升级设备固件？升级期间请勿断电。`))return;
  pb.style.display='block';bar.style.width='0%';msg.textContent='正在传输并写入备用分区...';
  const x=new XMLHttpRequest();
  x.open('POST','/api/ota');
  x.setRequestHeader('X-Pico-Portal','1');
  if(pinCode)x.setRequestHeader('X-Pico-Pin',pinCode);
  if(sha)x.setRequestHeader('X-Pico-SHA256',sha);
  x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded*100/e.total);bar.style.width=p+'%';msg.textContent='正在无线升级 ('+p+'%)...';}};
  x.onload=()=>{
    let d={};try{d=JSON.parse(x.responseText||'{}');}catch(e){}
    if(x.status===401||x.status===429)showPinBar(d.error||'需要配对码');
    msg.textContent=(x.status<300&&d.ok)?('✓ '+(d.message||'升级完成，设备即将重启')):('✗ '+(d.error||x.responseText||'升级失败'));
  };
  x.onerror=()=>{msg.textContent='✗ 连接中断，当前固件未更改';};
  x.send(f);
}
async function loadClippings(){
  const r=await fetch('/api/clippings',{headers:authHdrs()});
  if(r.status===401||r.status===429){showPinBar('请输入配对码查看摘录');return;}
  document.getElementById('clipBox').textContent=r.ok?(await r.text()||'暂无读书摘录'):'暂无读书摘录';
}
function pickSsid(s){
  document.getElementById('ssid').value=s;
  const p=document.getElementById('pwd');p.value='';p.focus();
  document.getElementById('wifiMsg').textContent='已选择「'+s+'」，请输入密码后点击保存。';
}
function sigBars(rssi){return rssi>=-55?'▂▄▆█':rssi>=-67?'▂▄▆_':rssi>=-78?'▂▄__':'▂___';}
async function loadWifiList(){
  const box=document.getElementById('wifiSavedBox'),badge=document.getElementById('wifiModeBadge');
  try{
    const r=await fetch('/api/wifi_list',{headers:authHdrs()});
    if(r.status===401||r.status===429){showPinBar('请输入配对码查看 Wi-Fi');return;}
    if(!r.ok)throw 0;
    const d=await r.json();
    badge.textContent=(d.mode==='sta'?'局域网直连: ':'本地热点: ')+(d.active_ssid||'');
    box.textContent='';
    if(!d.saved||!d.saved.length){
      const empty=document.createElement('div');empty.className='sub';
      empty.textContent='尚未保存局域网 Wi-Fi，可从下方扫描点选或手动添加';
      box.appendChild(empty);return;
    }
    d.saved.forEach(s=>{
      const row=document.createElement('div');row.className='row';
      const nameEl=document.createElement('div');nameEl.className='name';nameEl.textContent='📶 '+s;
      if(d.mode==='sta'&&d.active_ssid===s){
        const tag=document.createElement('span');tag.className='meta';tag.textContent=' [当前已连]';
        nameEl.appendChild(tag);
      }
      const acts=document.createElement('div');acts.className='acts';
      const pb=document.createElement('button');pb.textContent='改密';pb.addEventListener('click',()=>pickSsid(s));
      const db=document.createElement('button');db.textContent='删除';db.addEventListener('click',()=>delWifi(s));
      acts.append(pb,db);
      row.append(nameEl,acts);
      box.appendChild(row);
    });
  }catch(e){box.textContent='无法读取已保存列表';}
}
async function loadWifiScan(refresh){
  const box=document.getElementById('wifiScanBox'),btn=document.getElementById('scanBtn');
  if(refresh){btn.disabled=true;btn.textContent='扫描中...';box.textContent='正在扫描附近 2.4 GHz Wi-Fi（约 2 秒）...';}
  try{
    const r=await fetch('/api/wifi_scan'+(refresh?'?refresh=1':''),{headers:authHdrs()});
    if(r.status===401||r.status===429){showPinBar('请输入配对码扫描 Wi-Fi');return;}
    if(!r.ok)throw 0;
    const d=await r.json();
    box.textContent='';
    if(!d.aps||!d.aps.length){
      const empty=document.createElement('div');empty.className='sub';
      empty.textContent='暂未发现附近 2.4 GHz Wi-Fi，可点击右上角重新扫描';
      box.appendChild(empty);
    }else{
      d.aps.forEach(a=>{
        const row=document.createElement('div');row.className='row';row.style.cursor='pointer';
        row.addEventListener('click',()=>pickSsid(a.ssid));
        const nameEl=document.createElement('div');nameEl.className='name';nameEl.textContent=(a.auth?'🔒 ':'🔓 ')+a.ssid;
        const metaEl=document.createElement('div');metaEl.className='meta';metaEl.textContent=sigBars(a.rssi)+' '+a.rssi+'dBm · CH'+a.ch;
        row.append(nameEl,metaEl);
        box.appendChild(row);
      });
    }
  }catch(e){box.textContent='扫描失败，请稍后重试';}
  finally{if(refresh){btn.disabled=false;btn.textContent='🔍 重新扫描 2.4G';}}
}
async function delWifi(ssid){
  if(!confirm('确定删除已保存的 Wi-Fi「'+ssid+'」吗？'))return;
  const r=await postJson('/api/wifi_delete',{ssid});
  document.getElementById('wifiMsg').textContent=r.ok?'✓ 已删除「'+ssid+'」':'删除失败';
  loadWifiList();
}
async function saveWifi(){
  const ssid=document.getElementById('ssid').value.trim(),pwd=document.getElementById('pwd').value;
  if(!ssid){document.getElementById('wifiMsg').textContent='请输入 2.4 GHz Wi-Fi 名称';return;}
  const r=await postJson('/api/wifi_config',{ssid,password:pwd});
  if(r.ok){
    const d=await r.json().catch(()=>({}));
    document.getElementById('pwd').value='';
    document.getElementById('wifiMsg').textContent='✓ 已保存（共 '+(d.count||1)+' 组'+(d.sd_backed?'，已加密备份至 TF 卡':'')+'）。当前传书不断开，下次打开扫码传书将自动直连可用 Wi-Fi。';
    loadWifiList();
  }else{
    document.getElementById('wifiMsg').textContent='保存失败，请检查配对码、名称/密码长度或存储状态';
  }
}
loadList().finally(()=>{if(!pinRequired||pinCode)syncTimeOnce().then(()=>{if(clockSynced)loadList();});});
</script>
</body>
</html>
"""


def main() -> int:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    raw = PORTAL_HTML.encode("utf-8")
    compressed = gzip.compress(raw, compresslevel=9, mtime=0)
    assert len(compressed) < 12 * 1024, f"portal_ui.html.gz too large: {len(compressed)}"
    OUT.write_bytes(compressed)
    print(f"wrote {OUT} ({len(compressed)} bytes gzipped from {len(raw)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
