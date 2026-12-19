// The candle crosshair lands on the candle's centre across the whole plot, with the Reported liquidations pane open.
// That pane used the theme's zero plot padding while the chart pushes 10 px, so it was 20 px wider; the crosshair maps
// time from the chart's left to the last pane's right and drifted right by up to 10 px.
// Actual WASM with synthetic candles. No production data or account changes.
// Set CHROME_BIN for a system browser, or use Playwright Chromium.
// NODE_PATH=<Playwright modules> node tests/browser/crosshair_alignment_test.cjs <build dir> <evidence dir>
const assert=require('node:assert/strict'),fs=require('node:fs'),path=require('node:path'),http=require('node:http');
const {chromium}=require('playwright'),{wsServer,PNG}=require('playwright-core/lib/utilsBundle');
const [root,evidence]=process.argv.slice(2);assert.ok(root&&evidence);fs.mkdirSync(evidence,{recursive:true});
const cat=(...b)=>Buffer.concat(b),v=n=>{n=BigInt(n);const a=[];do{a.push(Number(n&127n)|(n>127n?128:0));n>>=7n;}while(n);return Buffer.from(a);};
const num=(i,n)=>cat(v(i*8),v(n)),bytes=(i,b)=>{b=Buffer.from(b);return cat(v(i*8+2),v(b.length),b)},dbl=(i,n)=>{const b=Buffer.alloc(8);b.writeDoubleLE(n);return cat(v(i*8+1),b)};
const pair={exchange:'binancef',symbol:'btcusdt'},pbpair=cat(bytes(1,pair.exchange),bytes(2,pair.symbol));
const envelope=(stream,tf,b)=>cat(bytes(1,pbpair),num(2,stream),num(3,tf),bytes(4,b),num(5,Date.now()));
const requests=[];
function candles(tf){const end=Math.floor(Date.now()/(tf*1000))*tf*1000,rows=[];for(let i=0;i<240;i++){
 const p=83000+Math.sin(i/11)*180;rows.push(bytes(2,cat(dbl(1,p),dbl(2,p+90),dbl(3,p-60),dbl(4,p+30),dbl(5,10+i%11),dbl(6,8),dbl(7,4),num(10,end-(240-i)*tf*1000),num(11,tf),num(12,1))));}return cat(num(1,tf),...rows);}
function depth(q){const step=q.timeframe*1000,rows=[];for(let t=Math.floor(q.start_time/step)*step;t<=q.end_time;t+=step){
 const levels=[];for(let k=0;k<120;k++)levels.push(dbl(7,82500+k*10),dbl(8,2+k%7),dbl(9,3+k%5));
 rows.push(bytes(1,cat(num(1,Math.min(t+step-60000,q.end_time)),bytes(2,pair.symbol),bytes(3,pair.exchange),bytes(4,q.mode),dbl(5,.1),dbl(6,10),...levels,dbl(10,82500),dbl(11,83700))));}return cat(...rows);}
const server=http.createServer((req,res)=>{res.setHeader('Cross-Origin-Opener-Policy','same-origin');res.setHeader('Cross-Origin-Embedder-Policy','require-corp');res.setHeader('Cache-Control','no-store');
 const pathname=new URL(req.url,'http://local').pathname,file=path.join(root,pathname==='/'||(pathname.startsWith('/terminal/')&&!path.extname(pathname))?'index.html':path.basename(pathname));
 if(!fs.existsSync(file)||fs.statSync(file).isDirectory()){res.setHeader('Content-Type','application/json');res.end('{}');return;}
 res.setHeader('Content-Type',file.endsWith('.html')?'text/html':file.endsWith('.js')?'text/javascript':file.endsWith('.wasm')?'application/wasm':'application/octet-stream');fs.createReadStream(file).pipe(res);});
const sockets=new wsServer({server});
sockets.on('connection',ws=>{ws.on('message',raw=>{const q=JSON.parse(raw);if(q.method==='get_historical_candles')ws.send(envelope(8,q.data.timeframe,candles(q.data.timeframe)));
 if(q.method==='get_historical_heatmap'){requests.push(q.data);ws.send(envelope(13,q.data.timeframe,depth(q.data)));}});});
(async()=>{await new Promise(r=>server.listen(0,'127.0.0.1',r));const base=`http://127.0.0.1:${server.address().port}`;
 const browser=await chromium.launch({headless:true,executablePath:process.env.CHROME_BIN,args:['--enable-unsafe-swiftshader']});
 try{const page=await browser.newPage({viewport:{width:1800,height:1100}});
  await page.addInitScript(()=>{window.__EDGEDEPTH_TEST_UI__=true;
   sessionStorage.setItem('edgedepth.workspace.tab.v1',JSON.stringify({version:1,layout:'',widgets:[{type:'chart',title:'',settings:{timeframe:60,chart_type:0,rt_mode:false,heatmap_enabled:false,chart_layer_defaults:2,liq_dense_field:false,liqmap2_rails:false,liqmap2_profile:false,liq_observed_enabled:true,candle_liq_strip:true,candle_bubbles:false,indicators:[]}}]}));});
  await page.goto(`${base}/terminal/binancef/btcusdt?ws=${encodeURIComponent(base.replace('http:','ws:')+'/ws')}`);
  await page.waitForFunction(()=>window.__EDGEDEPTH_UI_RECTS__&&window.__EDGEDEPTH_UI_RECTS__['chart.plot'],null,{timeout:120000});
  await page.waitForTimeout(6000);
  const rects=await page.evaluate(()=>({plot:window.__EDGEDEPTH_UI_RECTS__['chart.plot'],pane:window.__EDGEDEPTH_UI_RECTS__['chart.liq_pane']}));
  console.log('rects',JSON.stringify(rects));
  assert.ok(rects.plot&&rects.pane,'chart plot and liquidation pane marked (test UI on, pane open)');
  assert.ok(Math.abs(rects.pane[0]-rects.plot[0])<0.5&&Math.abs(rects.pane[2]-rects.plot[2])<0.5,
   `liquidation pane spans the chart's x extents: pane ${rects.pane[0]}..${rects.pane[2]}, chart ${rects.plot[0]}..${rects.plot[2]}`);
  const p=rects.plot,r={x0:p[0],y0:p[1],x1:p[2],y1:p[3]};
  for(const f of [0.1,0.3,0.6,0.9,0.97]){const x=r.x0+(r.x1-r.x0)*f,y=(r.y0+r.y1)/2;await page.mouse.move(x,y);await page.waitForTimeout(800);
   const c=await page.evaluate(()=>window.__EDGEDEPTH_UI_RECTS__['chart.crosshair']);
   const png=PNG.sync.read(await page.screenshot({path:path.join(evidence,'cross-'+f+'.png')}));
   // the candle body nearest the crosshair: coloured columns in the plot band
   const cx=c[0];
   const colored=x=>{let n=0;for(let yy=Math.round(r.y0)+5;yy<r.y1-5;yy++){const q=(yy*png.width+x)*4;const [R,G,B]=png.data.subarray(q,q+3);if((G>150&&R<120)||(R>180&&G<120))n++;}return n>3;};
   let L=Math.round(cx),Rr=Math.round(cx);let found=false;
   for(let d=0;d<40&&!found;d++){for(const x of [Math.round(cx)-d,Math.round(cx)+d]){if(colored(x)){L=Rr=x;found=true;break;}}}
   while(colored(L-1))L--;while(colored(Rr+1))Rr++;
   const offset=cx-(L+Rr)/2;
   console.log(JSON.stringify({at:f,mouseX:Math.round(x),crosshairX:+cx.toFixed(1),candle:[L,Rr],candleCentre:(L+Rr)/2,offset:+offset.toFixed(1)}));
   assert.ok(found,`a candle body near the crosshair at ${f}`);
   assert.ok(Math.abs(offset)<=1.5,`crosshair on the candle centre at ${f} of the plot: off by ${offset.toFixed(1)} px`);}
  console.log('PASS: crosshair on the candle centre across the plot, liquidation pane aligned');
 }finally{await browser.close();server.close();}})().catch(e=>{console.error('FAIL',e);process.exit(1);});
