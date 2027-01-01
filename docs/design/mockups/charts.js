// MOCKUP chart drawing with uPlot. Shows that the agreed marks are possible; not production code.
const probe=document.createElement('i');document.documentElement.append(probe);probe.style.display='none';
const col=n=>{probe.style.color=`var(${n})`;return getComputedStyle(probe).color};
const hm=(t,s)=>new Date(t*1000).toTimeString().slice(0,s?8:5);
const GAP={sleep:'PC asleep',stop:'Sentinel stopped normally',bad:'Sentinel ended unexpectedly',rec:'Sentinel failed to save'};
const AN={cpu:'High CPU',mem:'High memory'};
function pattern(ctx,kind){const r=devicePixelRatio,n=Math.round(6*r),c=document.createElement('canvas');c.width=c.height=n;const x=c.getContext('2d');
  if(kind=='sleep'){x.fillStyle=col('--state-asleep');x.beginPath();x.arc(n/2,n/2,1.1*r,0,7);x.fill()}
  else{x.strokeStyle=col('--state-unexpected');x.lineWidth=1.6*r;x.beginPath();for(const o of[-n,0,n]){x.moveTo(o,n);x.lineTo(o+n,0)}x.stroke()}
  return ctx.createPattern(c,'repeat')}
function gapFill(u,a,b,kind){const x=u.ctx,{top,height}=u.bbox,r=devicePixelRatio,w=Math.max(3*r,b-a);
  x.fillStyle=kind=='stop'?col('--state-stopped-fill'):pattern(x,kind);x.fillRect(a,top,w,height);if(kind=='stop'){x.fillStyle=col('--state-stopped');x.fillRect(a,top,w,3*r)}}
// d: {x, series:[{k:'cpu'|'memory', v}], gaps:[[from,to,kind]], an:[[from,to,'cpu'|'mem',open]], delays:[t], notes:[[from,to,text]], miss:[[from,to]]}
function chart(el,d,o={}){const r=devicePixelRatio,H=o.h||250;
  const grad=k=>u=>{const a=u.valToPos(0,'y',true),b=u.valToPos(o.max||100,'y',true);if(o.grey)return col('--muted-foreground');if(!isFinite(a+b))return col(`--${k}`);const g=u.ctx.createLinearGradient(0,a,0,b);g.addColorStop(0,col(`--${k}-low`));g.addColorStop(1,col(`--${k}-high`));return g};
  const tip=document.createElement('div');tip.className='tip';
  const ax={font:'12px Geist',stroke:()=>col('--muted-foreground'),ticks:{show:false}},grid={stroke:()=>col('--border'),width:1};
  const clip=(u,f)=>{const x=u.ctx,b=u.bbox;x.save();x.beginPath();x.rect(b.left,b.top,b.width,b.height);x.clip();f(x,b,t=>u.valToPos(t,'x',true));x.restore()};
  const back=u=>clip(u,(x,b,P)=>{const an=d.an||[];
    for(const a of an){const p=P(a[0]),w=Math.max(3*r,P(a[1])-p),two=an.some(z=>z[2]!=a[2]&&z[0]<a[1]&&a[0]<z[1]);
      x.fillStyle=col(`--${a[2]=='mem'?'memory':'cpu'}-anomaly${a[3]?'-open':''}`);x.fillRect(p,b.top+(two&&a[2]=='mem'?b.height/2:0),w,two?b.height/2:b.height)}
    for(const g of d.gaps||[])gapFill(u,P(g[0]),P(g[1]),g[2])});
  const front=u=>clip(u,(x,b,P)=>{x.fillStyle=col('--sampling-delay');for(const t of d.delays||[])x.fillRect(P(t)-r,b.top,2.5*r,b.height);
    x.font=`500 ${12*r}px Geist`;x.textAlign='center';x.textBaseline='middle';
    for(const[a,z,s]of d.notes||[]){const p=Math.max(b.left,P(a)),q=Math.min(b.left+b.width,P(z)),y=b.top+13*r;x.fillStyle=col('--card');const w=x.measureText(s).width+16*r;x.globalAlpha=.92;x.fillRect((p+q-w)/2,y-10*r,w,20*r);x.globalAlpha=1;x.fillStyle=col('--foreground');x.fillText(s,(p+q)/2,y);x.fillStyle=col('--muted-foreground');x.fillRect(q-r,b.top,r,b.height)}
    x.strokeStyle=col('--muted-foreground');x.lineWidth=1.5*r;x.setLineDash([3*r,4*r]);for(const[a,z]of d.miss||[]){const y=b.top+b.height-8*r;x.beginPath();x.moveTo(P(a),y);x.lineTo(P(z),y);x.stroke()}x.setLineDash([])});
  // Each line is named at its end, so that colour is not the only difference between them.
  const names=u=>{if(o.bare||o.solo)return;const x=u.ctx,b=u.bbox,at=d.series.map(s=>{let i=s.v.length-1;const mx=u.scales.x.max;while(i>0&&(s.v[i]==null||d.x[i]>mx))i--;return{n:s.n,y:u.valToPos(s.v[i],'y',true)}}).sort((a,b)=>a.y-b.y);if(at.length>1&&at[1].y-at[0].y<15*r){const m=(at[0].y+at[1].y)/2;at[0].y=m-7.5*r;at[1].y=m+7.5*r}x.save();x.font=`500 ${12*r}px Geist`;x.textAlign='left';x.textBaseline='middle';x.fillStyle=col('--foreground');for(const q of at)x.fillText(q.n,b.left+b.width+7*r,q.y);x.restore()};
  const cursor=u=>{const i=u.cursor.idx;if(i==null||u.cursor.left<0||o.replay){tip.innerHTML='';return}const t=d.x[i],g=(d.gaps||[]).find(g=>t>=g[0]&&t<=g[1]),nt=(d.notes||[]).find(n=>t>=n[0]&&t<=n[1]);
    const a=(d.an||[]).filter(a=>t>=a[0]-90&&t<=a[1]+90).map(a=>AN[a[2]]+(a[3]?' ('+a[3]+')':'')),dl=(d.delays||[]).some(q=>Math.abs(q-t)<120);if(dl)a.push('Sampling delay');const ms=(d.miss||[]).some(m=>t>=m[0]&&t<=m[1]);
    tip.innerHTML=`<div class="mut">${hm(t)}</div>`+(g?GAP[g[2]]:ms?'Not in the top groups':d.series.map(s=>s.v[i]==null?'':`<div><i class="sw line" style="background:var(--${s.k});margin:0 7px 3px 0"></i>${s.n}<b>${s.v[i].toFixed(s.v[i]<10?1:0)}%</b></div>`).join(''))+a.map(s=>`<div><strong>${s}</strong></div>`).join('')+(nt?`<div class="mut">${nt[2]}</div>`:'');
    const l=u.cursor.left;tip.style.left=(l>u.over.clientWidth-190?l-tip.offsetWidth-12:l+12)+'px';tip.style.top='6px'};
  const u=new uPlot({width:el.clientWidth,height:H,padding:[o.bare?4:14,o.bare?0:o.solo?20:62,0,0],legend:{show:false},scales:{x:{range:o.range?()=>o.range:undefined},y:{range:[0,o.max||100]}},
    axes:[{...ax,show:!o.bare,size:28,grid:{show:false},space:80,values:(u,v)=>v.map(t=>hm(t))},{...ax,show:!o.bare,size:44,grid,splits:[0,50,100],values:(u,v)=>v.map(x=>x+'%')}],
    cursor:{y:false,drag:{x:!o.replay,y:false},sync:o.sync?{key:o.sync}:undefined,points:{show:!o.bare,size:8,fill:(u,i)=>col('--'+d.series[i-1].k)}},
    series:[{},...d.series.map(s=>({stroke:grad(s.k),width:1.75,points:{show:false}}))],hooks:{drawClear:[back],draw:[front,names],setCursor:[cursor],setSize:[()=>h.move&&h.move()]}},[d.x,...d.series.map(s=>s.v)],el);
  u.over.append(tip);const h={u,destroy:()=>u.destroy(),resize:()=>u.setSize({width:el.clientWidth,height:H})};
  if(o.replay){const ph=document.createElement('div');ph.className='ph';u.over.append(ph);h.move=()=>ph.style.left=u.valToPos(d.x[o.replay.i()],'x')+'px';h.move();let dn=0;const go=e=>o.replay.set(u.posToIdx(e.clientX-u.over.getBoundingClientRect().left));
    u.over.onpointerdown=e=>{dn=1;u.over.setPointerCapture(e.pointerId);go(e)};u.over.onpointermove=e=>dn&&go(e);u.over.onpointerup=()=>dn=0;u.over.style.cursor='ew-resize'}
  return h}
