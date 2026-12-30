/* Vorlesen: Baustein aus dem 3F4-Lab Workbook (2.2), hier mit Tabellen samt Spaltennamen und Weiterlesen ins nächste Kapitel.
   Lesemarken, Tempo und Optionen in localStorage „collage-read-…“. */
(function(){
  const synth=window.speechSynthesis; if(!synth||typeof SpeechSynthesisUtterance==="undefined")return;
  const LS={get(k,d){try{const v=localStorage.getItem(k);return v==null?d:JSON.parse(v);}catch(e){return d;}},
            set(k,v){try{localStorage.setItem(k,JSON.stringify(v));}catch(e){}}};
  let voice=null; const pick=()=>{const vs=synth.getVoices();voice=vs.find(v=>/^de(-|_)DE/i.test(v.lang))||vs.find(v=>/^de/i.test(v.lang))||null;};
  pick(); if(synth.onvoiceschanged!==undefined)synth.onvoiceschanged=pick;
  const say=t=>t.replace(/[★]/g,"Stern ").replace(/◀/g,"links").replace(/▶/g,"rechts").replace(/≥\s*/g,"mindestens ").replace(/−(?=\d)/g,"minus ").replace(/(\d)\s*–\s*(?=\d)/g,"$1 bis ").replace(/↗\s?Stelle/g,"").replace(/\b1[ -]?V\/O[ck]t\.?/gi,"ein Volt pro Oktave").replace(/V\/O[ck]t\.?/g,"Volt pro Oktave").replace(/→/g," nach ").replace(/↔/g," bis ").replace(/≈/g,"etwa ").replace(/Vpp/g," Volt Spitze-Spitze").replace(/dB\/Okt\./g,"Dezibel pro Oktave").replace(/±/g,"plus minus ").replace(/·/g,", ").replace(/×/g," mal ").replace(/(\d),(\d)/g,"$1 Komma $2").replace(/\s+/g," ").trim();
  const SECT="section.chapter";
  const OPTS=[["tbl","Tabellen",true],["cap","Bildunterschriften",true]];
  let opt=Object.assign({},...OPTS.map(o=>({[o[0]]:o[2]})),LS.get("collage-read-opts",{}));
  let follow=LS.get("collage-read-follow",true), dockOn=LS.get("collage-read-dock",true), cont=LS.get("collage-read-cont",true);
  let rate=LS.get("collage-read-rate",1); if(![0.85,1,1.2].includes(rate))rate=1;
  const marks=LS.get("collage-read-marks",{});
  const RATES='<option value="0.85">langsam</option><option value="1">normal</option><option value="1.2">schneller</option>';

  /* -- Text einsammeln -- */
  const BLOCK="h2,h3,h4,p,li,figcaption";
  const SKIP=".reader,.rd-dock,svg";
  const txt=(e,nested)=>{const c=e.cloneNode(true);c.querySelectorAll("svg,img,.reader,.toc-back"+(nested?",ul,ol":"")).forEach(n=>n.remove());
    c.querySelectorAll("br").forEach(n=>n.replaceWith(", "));return c.textContent.replace(/\s+/g," ").trim();};
  /* Zeile mit Spaltennamen: „A Rate. Bereich: 1/1 … 4/1. Standard: 1/1“ */
  function rowText(tr){const h=tr.closest("table").rows[0].cells;
    return [...tr.cells].map((c,i)=>{const v=txt(c);return !v?"":i&&h[i]?txt(h[i])+": "+v:v;}).filter(Boolean).join(". ");}
  function collect(root){
    const out=[], taken=new Set();
    root.querySelectorAll(BLOCK+(opt.tbl?",tr":"")).forEach(e=>{
      if(e.closest(SKIP))return;
      if(e.closest(SECT)!==root)return;
      if(!e.getClientRects().length)return;            /* zugeklappt oder ausgeblendet */
      const tb=e.closest(".tbl,table");
      if(e.matches("tr")){
        if([...e.cells].every(c=>c.tagName==="TH"))return;
        const t=rowText(e); if(t)out.push({el:e,text:t}); return;
      }
      if(tb)return;                                     /* Zellinhalt kommt über die Zeile */
      if(!opt.cap&&e.closest("figcaption"))return;
      for(let a=e.parentElement;a&&a!==root;a=a.parentElement)if(taken.has(a))return;   /* steckt schon in einem gelesenen Block */
      const nested=!!e.querySelector("ul,ol"), n=e.matches("h2")&&root.querySelector(".pn");
      const t=(n?n.textContent+". ":"")+txt(e,nested)+(e.matches("h2,h3,h4")?".":"");
      if(t.length>1){out.push({el:e,text:t});if(!nested)taken.add(e);}
    });
    return out;
  }
  function chunks(t){const out=[];t.split(/(?<=[.!?:;])\s+/).forEach(s=>{while(s.length>200){let i=s.lastIndexOf(", ",200);if(i<80)i=s.lastIndexOf(" ",200);if(i<1)i=200;out.push(s.slice(0,i+1));s=s.slice(i+1).trim();}if(s)out.push(s);});return out;}

  /* -- Zustand -- */
  let cur=null, gen=0;   /* cur: {B,items,idx,j,parts,state,away} */
  const B=[...document.querySelectorAll("[data-reader]")].map((bar,k)=>{
    const root=bar.closest(SECT); const id=(root&&root.id)||("rd"+k);
    const h=root&&root.querySelector("h2,h3"); return {bar,root,id,title:h?h.textContent.replace(/\s+/g," ").trim():""};
  }).filter(b=>b.root);
  const byRoot=new Map(B.map(b=>[b.root,b]));
  const nowItem=()=>cur&&cur.items[Math.min(cur.idx,cur.items.length-1)];

  function saveMark(){ if(!cur)return; const it=cur.items[cur.idx];
    if(!it||cur.idx===0&&cur.j===0){delete marks[cur.B.id];}
    else marks[cur.B.id]={i:cur.idx,n:cur.items.length,t:it.text.slice(0,60)};
    LS.set("collage-read-marks",marks); }
  function markIndex(b,items){const m=marks[b.id]; if(!m)return 0;
    let best=-1,d=1e9; items.forEach((it,i)=>{if(it.text.slice(0,60)===m.t&&Math.abs(i-m.i)<d){d=Math.abs(i-m.i);best=i;}});
    return best>=0?best:Math.min(m.i,items.length-1);}
  function inView(el){const r=el.getBoundingClientRect();return r.bottom>70&&r.top<innerHeight-90;}
  function hilite(){
    document.querySelectorAll(".reading").forEach(e=>e.classList.remove("reading"));
    const it=nowItem(); if(!it)return; it.el.classList.add("reading");
    if(cur.away&&inView(it.el))cur.away=false;
    if(follow&&!cur.away&&!inView(it.el)){try{it.el.scrollIntoView({block:"center",behavior:"smooth"});}catch(e){}}
    ui();
  }
  function speakLoop(g){
    if(g!==gen||!cur||cur.state!=="play")return;
    if(cur.idx>=cur.items.length){finish();return;}
    const it=cur.items[cur.idx];
    if(!cur.parts){cur.parts=chunks(say(it.text));hilite();}
    if(cur.j>=cur.parts.length){cur.idx++;cur.j=0;cur.parts=null;saveMark();speakLoop(g);return;}
    const u=new SpeechSynthesisUtterance(cur.parts[cur.j]); u.lang="de-DE"; if(voice)u.voice=voice; u.rate=rate;
    u.onend=()=>{if(g!==gen)return;cur.j++;speakLoop(g);};
    u.onerror=e=>{if(g!==gen||e.error==="interrupted"||e.error==="canceled")return;cur.j++;speakLoop(g);};
    synth.speak(u);
  }
  function play(){ if(!cur)return; const g=++gen, busy=synth.speaking||synth.pending; synth.cancel(); cur.state="play"; hilite();
    /* Safari (iOS) will den ersten Start direkt im Tipp; nach cancel() braucht Chrome eine kurze Pause */
    if(busy)setTimeout(()=>speakLoop(g),80); else speakLoop(g); }
  function pause(){ if(!cur)return; gen++; synth.cancel(); cur.state="pause"; saveMark(); ui(); }
  function stop(){ gen++; synth.cancel(); if(cur){saveMark(); cur.B.root.removeAttribute("data-rd-active"); cur.items.forEach(it=>it.el.classList.remove("rd-item"));}
    document.querySelectorAll(".reading").forEach(e=>e.classList.remove("reading")); cur=null; ui(); }
  function finish(){ const b=cur&&cur.B; stop(); if(b){delete marks[b.id];LS.set("collage-read-marks",marks);ui();setStatus(b,"fertig");
      const nx=cont&&B[B.indexOf(b)+1]; if(nx)start(nx,0);} }
  function start(b,from){ stop(); const items=collect(b.root); if(!items.length){setStatus(b,"kein Vorlesetext");return;}
    cur={B:b,items,idx:Math.max(0,Math.min(from,items.length-1)),j:0,parts:null,state:"play",away:false};
    b.root.setAttribute("data-rd-active",""); items.forEach(it=>it.el.classList.add("rd-item")); play(); }
  function jump(i,andPlay){ if(!cur)return; cur.idx=Math.max(0,Math.min(i,cur.items.length-1)); cur.j=0; cur.parts=null; cur.away=false;
    if(andPlay||cur.state==="play")play(); else {saveMark();hilite();} }
  function rebuild(){ if(!cur)return; const old=nowItem(), wasPlay=cur.state==="play";
    cur.items.forEach(it=>it.el.classList.remove("rd-item")); const items=collect(cur.B.root);
    let i=old?items.findIndex(it=>it.el===old.el):0;
    if(i<0&&old)i=items.findIndex(it=>old.el.compareDocumentPosition(it.el)&Node.DOCUMENT_POSITION_FOLLOWING);
    if(i<0)i=items.length-1; cur.items=items; items.forEach(it=>it.el.classList.add("rd-item"));
    const same=old&&items[i]&&items[i].el===old.el; cur.idx=Math.max(0,i);
    if(!same){cur.j=0;cur.parts=null;}
    if(wasPlay&&!same)play(); else hilite(); }
  function fromHere(b){ const items=collect(b.root); const y=innerHeight*0.18;
    let i=items.findIndex(it=>it.el.getBoundingClientRect().bottom>y); start(b,i<0?0:i); }

  /* -- Leisten am Abschnittskopf ausbauen -- */
  function setStatus(b,t){const s=b.bar.querySelector(".rs");if(s)s.textContent=t;}
  function optBox(){return '<details class="rd-opt"><summary title="Was beim Vorlesen ausgelassen wird">Optionen</summary><div class="rd-optbox">'+
    '<span class="rd-oh">Mitlesen</span>'+OPTS.map(o=>`<label><input type="checkbox" data-o="${o[0]}"> ${o[1]}</label>`).join("")+
    '<span class="rd-oh">Verhalten</span><label><input type="checkbox" data-o="follow"> Seite scrollt mit</label>'+
    '<label><input type="checkbox" data-o="cont"> Danach nächstes Kapitel</label>'+
    '<label><input type="checkbox" data-o="dock"> Leiste „Ab hier“ unten einblenden</label>'+
    '<button type="button" class="rd-clear">Alle Lesemarken löschen</button></div></details>';}
  B.forEach(b=>{
    const bar=b.bar; bar.hidden=false;
    const play_=bar.querySelector(".rd-play"), stop_=bar.querySelector(".rd-stop"), rsel=bar.querySelector(".rd-rate");
    const rew=document.createElement("button"); rew.type="button"; rew.className="rd-rew"; rew.textContent="↺ Von vorn"; rew.title="Abschnitt von Anfang an vorlesen";
    play_.after(rew);
    const heads=[...b.root.querySelectorAll("h3,h4")].filter(h=>h.closest(SECT)===b.root&&!h.closest(SKIP));
    if(heads.length){const sel=document.createElement("select"); sel.className="rd-jump"; sel.setAttribute("aria-label","Vorlesen ab Überschrift");
      sel.innerHTML='<option value="">Start bei …</option>'+heads.map((h,i)=>`<option value="${i}">${h.textContent.replace(/\s+/g," ").trim().slice(0,70).replace(/</g,"&lt;")}</option>`).join("");
      sel.addEventListener("change",()=>{const h=heads[+sel.value]; sel.value=""; if(!h)return;
        const items=collect(b.root); let i=items.findIndex(it=>it.el===h);
        if(i<0)i=items.findIndex(it=>h.compareDocumentPosition(it.el)&Node.DOCUMENT_POSITION_FOLLOWING); start(b,Math.max(0,i));});
      rew.after(sel);}
    rsel.innerHTML=RATES; rsel.value=String(rate);
    stop_.insertAdjacentHTML("afterend",optBox());
    play_.addEventListener("click",()=>{
      if(cur&&cur.B===b){cur.state==="play"?pause():play();return;}
      const items=collect(b.root); start(b,markIndex(b,items));
    });
    rew.addEventListener("click",()=>{delete marks[b.id];LS.set("collage-read-marks",marks);start(b,0);});
    stop_.addEventListener("click",()=>{ if(cur&&cur.B===b)stop(); });
  });

  /* -- Optionen, Tempo: gelten überall -- */
  function syncOpts(){document.querySelectorAll(".rd-opt input[data-o]").forEach(i=>{const k=i.dataset.o;i.checked=k==="follow"?follow:k==="dock"?dockOn:k==="cont"?cont:!!opt[k];});
    document.querySelectorAll(".rd-rate").forEach(s=>s.value=String(rate));}
  document.addEventListener("change",e=>{const t=e.target;
    if(t.matches(".rd-opt input[data-o]")){const k=t.dataset.o;
      if(k==="follow"){follow=t.checked;LS.set("collage-read-follow",follow);}
      else if(k==="cont"){cont=t.checked;LS.set("collage-read-cont",cont);}
      else if(k==="dock"){dockOn=t.checked;LS.set("collage-read-dock",dockOn);dockPos();}
      else{opt[k]=t.checked;LS.set("collage-read-opts",opt);rebuild();}
      syncOpts();}
    else if(t.matches(".rd-rate")){rate=parseFloat(t.value)||1;LS.set("collage-read-rate",rate);syncOpts();if(cur&&cur.state==="play")play();}
  });
  document.addEventListener("click",e=>{if(e.target.matches(".rd-clear")){Object.keys(marks).forEach(k=>delete marks[k]);LS.set("collage-read-marks",marks);ui();}});
  syncOpts();

  /* -- Schwebende Leiste -- */
  const D=document.createElement("div"); D.className="rd-dock"; D.id="rdDock"; D.hidden=true; D.setAttribute("role","region"); D.setAttribute("aria-label","Vorlesen");
  D.innerHTML='<span class="rd-idle"><button type="button" data-a="here" title="Ab dem ersten sichtbaren Absatz vorlesen">▶ Ab hier vorlesen</button>'+
    '<button type="button" data-a="mark" title="Bei der Lesemarke dieses Abschnitts weiterlesen">↪ Lesemarke</button>'+
    '<button type="button" data-a="hide" class="rd-x" title="Leiste ausblenden (wieder einschalten unter Optionen)" aria-label="Leiste ausblenden">×</button></span>'+
    '<span class="rd-act"><span class="rd-where" aria-live="polite"></span>'+
    '<button type="button" data-a="prev" title="Absatz zurück" aria-label="Absatz zurück">⏮</button>'+
    '<button type="button" data-a="toggle" class="on" aria-label="Pause">❚❚</button>'+
    '<button type="button" data-a="next" title="Absatz vor" aria-label="Absatz vor">⏭</button>'+
    '<button type="button" data-a="find" title="Zur vorgelesenen Stelle" aria-label="Zur Stelle">◎</button>'+
    '<button type="button" data-a="stop" title="Stopp (Lesemarke bleibt)" aria-label="Stopp">■</button>'+
    '<select class="rd-rate" aria-label="Tempo">'+RATES+'</select></span>';
  document.body.appendChild(D); syncOpts();
  let viewB=null;
  D.addEventListener("click",e=>{const a=e.target.closest("[data-a]"); if(!a)return; const k=a.dataset.a;
    if(k==="here"&&viewB)fromHere(viewB);
    else if(k==="mark"&&viewB)start(viewB,markIndex(viewB,collect(viewB.root)));
    else if(k==="hide"){dockOn=false;LS.set("collage-read-dock",false);syncOpts();dockPos();}
    else if(!cur)return;
    else if(k==="toggle")cur.state==="play"?pause():play();
    else if(k==="prev")jump(cur.j>0&&cur.state==="play"?cur.idx:cur.idx-1);
    else if(k==="next")jump(cur.idx+1);
    else if(k==="find"){cur.away=false;const it=nowItem();if(it)try{it.el.scrollIntoView({block:"center",behavior:"smooth"});}catch(e){}}
    else if(k==="stop")stop();
  });
  function sectionInView(){ const y=innerHeight*0.4; let best=null,h=1e12;
    for(const b of B){const r=b.root.getBoundingClientRect(); if(r.top<=y&&r.bottom>=y&&r.height<h){h=r.height;best=b;}} return best; }
  function dockPos(){
    if(cur){D.hidden=false;D.classList.add("active");return;}
    D.classList.remove("active");
    viewB=dockOn?sectionInView():null;
    const show=!!viewB&&!inView(viewB.bar);
    D.hidden=!show; if(show)D.querySelector('[data-a="mark"]').hidden=!marks[viewB.id];
  }
  let raf=0; addEventListener("scroll",()=>{if(!raf)raf=requestAnimationFrame(()=>{raf=0;dockPos();});},{passive:true});
  ["wheel","touchmove"].forEach(ev=>addEventListener(ev,()=>{if(cur&&cur.state==="play")cur.away=true;},{passive:true}));

  function ui(){
    B.forEach(b=>{const p=b.bar.querySelector(".rd-play"), rew=b.bar.querySelector(".rd-rew"), m=marks[b.id];
      if(cur&&cur.B===b){p.classList.toggle("on",cur.state==="play");p.textContent=cur.state==="play"?"❚❚ Pause":"▶ Weiter";rew.hidden=false;
        setStatus(b,(cur.state==="play"?"liest":"pausiert")+" · "+(Math.min(cur.idx+1,cur.items.length))+"/"+cur.items.length);}
      else{p.classList.remove("on");p.textContent=m?"▶ Weiter":"▶ Vorlesen";rew.hidden=!m;
        p.title=m?"Bei der Lesemarke weiterlesen (Absatz "+(m.i+1)+" von "+m.n+")":"Abschnitt vorlesen";
        setStatus(b,m?"Lesemarke "+(m.i+1)+"/"+m.n:"");}
    });
    if(cur){const t=D.querySelector('[data-a="toggle"]');t.textContent=cur.state==="play"?"❚❚":"▶";t.classList.toggle("on",cur.state==="play");
      t.setAttribute("aria-label",cur.state==="play"?"Pause":"Weiter");
      D.querySelector(".rd-where").textContent=(cur.B.title.slice(0,34))+" · "+Math.min(cur.idx+1,cur.items.length)+"/"+cur.items.length+(cur.state==="pause"?" · pausiert":"");}
    dockPos();
  }

  /* -- Klick auf einen Absatz: dort weiterlesen (nur solange Vorlesen läuft oder pausiert ist) -- */
  document.addEventListener("click",e=>{
    if(!cur||e.defaultPrevented||!cur.B.root.contains(e.target))return;
    if(e.target.closest("a,button,input,select,textarea,label,summary,.reader,.rd-dock,svg,.play,.knobs"))return;
    const s=getSelection&&getSelection(); if(s&&String(s).length>2)return;
    const i=cur.items.findIndex(it=>it.el.contains(e.target)); if(i>=0)jump(i,true);
  });
  document.addEventListener("toggle",e=>{if(cur&&e.target.matches&&e.target.matches("details")&&cur.B.root.contains(e.target)&&!e.target.closest(".reader"))rebuild();},true);
  document.addEventListener("keydown",e=>{if(e.key==="Escape"&&cur&&!e.target.closest("input,select,textarea"))pause();});
  addEventListener("pagehide",()=>{saveMark();synth.cancel();});
  ui();
})();

/* Inhaltsleiste: aktives Kapitel, auf dem Telefon und in der E-Book-Ansicht zugeklappt */
(function(){
  const box=document.getElementById("tocbox"), R=document.documentElement;
  const narrow=()=>matchMedia("(max-width:980px)").matches||R.getAttribute("data-xof-theme")==="ebook";
  const fit=()=>{box.open=!narrow();};
  fit(); addEventListener("xof-theme",fit); matchMedia("(max-width:980px)").addEventListener("change",fit);
  const links=[...box.querySelectorAll("nav a")];
  if("IntersectionObserver" in window){
    const io=new IntersectionObserver(es=>es.forEach(e=>{if(e.isIntersecting)links.forEach(a=>a.classList.toggle("on",a.hash==="#"+e.target.id));}),{rootMargin:"0px 0px -75% 0px"});
    links.forEach(a=>{const t=document.getElementById(a.hash.slice(1));if(t)io.observe(t);});
  }
  links.forEach(a=>a.addEventListener("click",()=>{if(narrow())box.open=false;}));
})();
