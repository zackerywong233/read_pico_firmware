#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mindreset
# SPDX-License-Identifier: MIT
"""Generate assets/portal_ui.html.gz (< 8 KB responsive mobile file manager UI)."""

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
header{border-bottom:2px solid var(--ink);padding-bottom:10px;margin-bottom:14px;display:flex;justify-content:space-between;align-items:baseline}
h1{font-size:18px}
.sub{font-size:12px;color:var(--sub)}
.tabs{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin-bottom:12px}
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
input[type=text],input[type=password]{border:1px solid var(--bd);padding:8px 10px;border-radius:5px;font-size:13.5px;width:100%;margin-bottom:8px}
pre{background:#f2f1ec;padding:10px;border-radius:5px;font-size:12.5px;white-space:pre-wrap;max-height:280px;overflow:auto;margin-top:8px}
</style>
</head>
<body>
<header>
  <h1>墨简 (PicoPure) · 无线传书</h1>
  <span class="sub" id="freeInfo">连接中...</span>
</header>

<div class="tabs">
  <button class="on" onclick="switchRoot('/Books',this)">📚 书籍</button>
  <button onclick="switchRoot('/Fonts',this)">🔤 字体</button>
  <button onclick="switchRoot('/Dicts',this)">📖 词典</button>
  <button onclick="showPanel('more',this)">✂️ 摘录/配网</button>
</div>

<div id="filesPanel">
  <div class="card">
    <div class="toolbar">
      <span class="path" id="curDir">/Books</span>
      <button onclick="goUp()">⬆ 上级</button>
      <button onclick="mkDir()">+ 新建文件夹</button>
      <label class="btn" style="background:#181818;color:#fff">
        📤 上传文件<input type="file" id="fileIn" multiple hidden onchange="uploadFiles(this.files)">
      </label>
    </div>
    <div class="sub" id="upStatus">支持 TXT / EPUB / MD / MOBI / AZW / FB2 / CBZ / HTML / RTF 书籍、TTF / OTF / TTC 字体、.pdict / StarDict 词典</div>
    <div class="prog" id="progBox"><div id="progBar"></div></div>
  </div>
  <div class="card" id="listBox">加载目录中...</div>
</div>

<div id="morePanel" style="display:none">
  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:6px">
      <strong>📊 ORD-1 开放阅读数据 (/ReadingData)</strong>
      <div>
        <a class="btn" href="/api/reading_data?file=progress.tsv" download="progress.tsv">进度表 .tsv</a>
        <a class="btn" href="/api/reading_data?file=daily_stats.tsv" download="daily_stats.tsv">热力统计 .tsv</a>
        <a class="btn" href="/api/reading_data?file=excerpts.jsonl" download="excerpts.jsonl">金句 .jsonl</a>
      </div>
    </div>
    <div class="sub" style="margin-top:6px">遵循跨固件开放轻量规范 ORD-1 保存在 TF 卡 /ReadingData 目录，其他兼容固件可直接读取展示。</div>
  </div>
  <div class="card">
    <div style="display:flex;justify-content:space-between;align-items:center">
      <strong>📄 读书摘录.md</strong>
      <a class="btn" href="/api/clippings?download=1" download="读书摘录.md">下载 .md</a>
    </div>
    <pre id="clipBox">加载中...</pre>
  </div>
  <div class="card">
    <strong style="display:block;margin-bottom:8px">📶 保存家庭局域网 Wi-Fi（下次免切热点直连）</strong>
    <input type="text" id="ssid" placeholder="家庭 Wi-Fi 名称 (2.4 GHz SSID)">
    <input type="password" id="pwd" placeholder="Wi-Fi 密码">
    <button class="on" style="width:100%" onclick="saveWifi()">保存凭证至设备</button>
    <div class="sub" id="wifiMsg" style="margin-top:6px"></div>
  </div>
</div>

<script>
let cur='/Books',rootDir='/Books';
function fmtSize(b){if(b<1024)return b+' B';if(b<1048576)return(b/1024).toFixed(1)+' KB';return(b/1048576).toFixed(2)+' MB';}
function setTab(btn){document.querySelectorAll('.tabs button').forEach(x=>x.classList.remove('on'));btn.classList.add('on');}
function switchRoot(r,btn){setTab(btn);rootDir=r;cur=r;document.getElementById('filesPanel').style.display='';document.getElementById('morePanel').style.display='none';loadList();}
function showPanel(p,btn){setTab(btn);document.getElementById('filesPanel').style.display='none';document.getElementById('morePanel').style.display='';loadClippings();}
async function loadList(){
  document.getElementById('curDir').textContent=cur;
  const r=await fetch('/api/list?dir='+encodeURIComponent(cur));
  const d=await r.json();
  if(d.free_mb!==undefined)document.getElementById('freeInfo').textContent='剩余 '+d.free_mb+' MB';
  const box=document.getElementById('listBox');
  if(!d.items||!d.items.length){box.innerHTML='<div class="sub">当前目录为空，点击右上角上传文件</div>';return;}
  box.innerHTML=d.items.map(it=>{
    const p=(cur==='/'?'':cur)+'/'+it.name;
    const icon=it.is_dir?'📁':'📄';
    return `<div class="row">
      <div class="name" onclick="${it.is_dir?`enterDir('${p.replace(/'/g,"\\'")}')`:''}">${icon} ${esc(it.name)}</div>
      <div class="meta">${it.is_dir?'目录':fmtSize(it.size)}</div>
      <div class="acts">
        <button onclick="renItem('${p.replace(/'/g,"\\'")}','${it.name.replace(/'/g,"\\'")}')">改名</button>
        <button onclick="delItem('${p.replace(/'/g,"\\'")}')">删除</button>
      </div>
    </div>`;
  }).join('');
}
function esc(s){return s.replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function enterDir(p){cur=p;loadList();}
function goUp(){if(cur===rootDir||cur.length<=1)return;const i=cur.lastIndexOf('/');cur=i<=0?rootDir:cur.slice(0,i);loadList();}
async function mkDir(){const n=prompt('新建文件夹名称：');if(!n)return;await fetch('/api/mkdir',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({dir:cur,name:n})});loadList();}
async function renItem(p,old){const n=prompt('修改名称为：',old);if(!n||n===old)return;await fetch('/api/rename',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({path:p,new_name:n})});loadList();}
async function delItem(p){if(!confirm('确定删除 '+p+' 吗？'))return;await fetch('/api/delete',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({path:p})});loadList();}
async function uploadFiles(files){
  if(!files.length)return;
  const pb=document.getElementById('progBox'),bar=document.getElementById('progBar'),st=document.getElementById('upStatus');
  pb.style.display='block';
  for(let i=0;i<files.length;i++){
    const f=files[i];
    st.textContent=`正在上传 (${i+1}/${files.length}): ${f.name}`;
    await new Promise((res,rej)=>{
      const x=new XMLHttpRequest();
      x.open('POST',`/api/upload?dir=${encodeURIComponent(cur)}&name=${encodeURIComponent(f.name)}`);
      x.upload.onprogress=e=>{if(e.lengthComputable)bar.style.width=Math.round(e.loaded*100/e.total)+'%';};
      x.onload=()=>x.status<300?res():rej(x.responseText);
      x.onerror=rej;
      x.send(f);
    });
  }
  st.textContent='✓ 上传已完成！';
  setTimeout(()=>{pb.style.display='none';bar.style.width='0%';},1200);
  document.getElementById('fileIn').value='';
  loadList();
}
async function loadClippings(){
  const r=await fetch('/api/clippings');
  document.getElementById('clipBox').textContent=r.ok?(await r.text()||'暂无读书摘录'):'暂无读书摘录';
}
async function saveWifi(){
  const ssid=document.getElementById('ssid').value.trim(),pwd=document.getElementById('pwd').value;
  if(!ssid)return;
  const r=await fetch('/api/wifi_config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid,password:pwd})});
  document.getElementById('wifiMsg').textContent=r.ok?'✓ 已保存！下次进入扫码传书将优先自动连接该 Wi-Fi。':'保存失败';
}
loadList();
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
