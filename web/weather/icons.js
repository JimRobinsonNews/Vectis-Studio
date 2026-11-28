// Animated weather icons (inline SVG, 100x100). WX.icon(symbolIdx, px) -> SVG string. Meteomatics weather_symbol idx:
// 1 clear, 2 mostly clear, 3 partly cloudy, 4 cloudy, 5 rain, 6 rain+snow, 7 snow, 8 showers, 9 snow showers,
// 10 sleet, 11 light fog, 12 dense fog, 13 freezing rain, 14 thunderstorm, 15 drizzle, 16 dust storm; +100 = night.
(function(){
let uid=0;
const css=`
.wx{display:block;overflow:visible}
.wx .rays,.wx .glow,.wx .c1,.wx .c2,.wx .drop,.wx .drizzle,.wx .flake,.wx .bolt,.wx .bar,.wx .star{transform-box:fill-box}
@keyframes wx-rot{to{transform:rotate(360deg)}}
@keyframes wx-pulse{0%,100%{opacity:.7;transform:scale(1)}50%{opacity:1;transform:scale(1.08)}}
@keyframes wx-drift{0%,100%{transform:translateX(-3px)}50%{transform:translateX(4px)}}
@keyframes wx-drift2{0%,100%{transform:translateX(4px)}50%{transform:translateX(-3px)}}
@keyframes wx-fall{0%{transform:translateY(-8px);opacity:0}15%{opacity:1}85%{opacity:1}100%{transform:translateY(16px);opacity:0}}
@keyframes wx-snow{0%{transform:translate(0,-8px);opacity:0}15%{opacity:1}50%{transform:translate(3px,4px)}85%{opacity:1}100%{transform:translate(-2px,16px);opacity:0}}
@keyframes wx-flash{0%,55%,100%{opacity:.25}60%{opacity:1}65%{opacity:.3}70%{opacity:1}80%{opacity:.25}}
@keyframes wx-slide{0%,100%{transform:translateX(-5px)}50%{transform:translateX(6px)}}
@keyframes wx-twinkle{0%,100%{opacity:.25}50%{opacity:1}}
.wx .rays{transform-origin:center;animation:wx-rot 36s linear infinite}
.wx .glow{transform-origin:center;animation:wx-pulse 4s ease-in-out infinite}
.wx .c1{animation:wx-drift 7s ease-in-out infinite}
.wx .c2{animation:wx-drift2 9s ease-in-out infinite}
.wx .drop{animation:wx-fall 1.1s linear infinite}
.wx .drizzle{animation:wx-fall 1.8s linear infinite}
.wx .flake{animation:wx-snow 2.6s linear infinite}
.wx .bolt{animation:wx-flash 2.4s linear infinite;transform-origin:center}
.wx .bar{animation:wx-slide 5s ease-in-out infinite}
.wx .star{animation:wx-twinkle 3s ease-in-out infinite}
`;
const st=document.createElement('style');st.textContent=css;document.head.appendChild(st);

function defs(id){return `<defs>
<radialGradient id="sun${id}" cx="40%" cy="38%" r="70%"><stop offset="0" stop-color="#fff6b0"/><stop offset=".55" stop-color="#ffc83d"/><stop offset="1" stop-color="#ff9d1c"/></radialGradient>
<radialGradient id="moon${id}" cx="35%" cy="35%" r="75%"><stop offset="0" stop-color="#fffdf2"/><stop offset="1" stop-color="#cfd6e6"/></radialGradient>
<radialGradient id="gl${id}"><stop offset=".45" stop-color="#ffd45a" stop-opacity=".55"/><stop offset="1" stop-color="#ffd45a" stop-opacity="0"/></radialGradient>
<radialGradient id="mg${id}"><stop offset=".5" stop-color="#cfd8f5" stop-opacity=".4"/><stop offset="1" stop-color="#cfd8f5" stop-opacity="0"/></radialGradient>
<linearGradient id="cl${id}" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#ffffff"/><stop offset="1" stop-color="#c4d0e4"/></linearGradient>
<linearGradient id="cd${id}" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#9aa6bd"/><stop offset="1" stop-color="#5f6c86"/></linearGradient>
<linearGradient id="cs${id}" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#6c5f86"/><stop offset="1" stop-color="#3e3558"/></linearGradient>
</defs>`}
const CLOUD="M26 74Q9 74 9 57Q9 43 25 42Q29 24 49 24Q68 24 72 41Q91 42 91 58Q91 74 73 74Z";
const cloud=(id,x,y,s,fill,cls)=>`<g class="${cls||''}"><path transform="translate(${x} ${y}) scale(${s})" d="${CLOUD}" fill="url(#${fill}${id})"/></g>`;
const sun=(id,x,y,s)=>{let r='';for(let i=0;i<8;i++)r+=`<rect x="-3" y="-47" width="6" height="15" rx="3" transform="rotate(${i*45})" fill="#ffc83d"/>`;
  return `<g transform="translate(${x} ${y}) scale(${s})"><g class="rays">${r}</g><circle class="glow" r="44" fill="url(#gl${id})"/><circle r="22" fill="url(#sun${id})"/></g>`};
const moon=(id,x,y,s)=>`<g transform="translate(${x} ${y}) scale(${s})"><circle class="glow" r="42" fill="url(#mg${id})"/><path d="M8-26A28 28 0 1 0 26 14A22 22 0 0 1 8-26Z" fill="url(#moon${id})"/></g>`;
const stars=()=>`<g fill="#fff"><circle class="star" cx="78" cy="22" r="2"/><circle class="star" style="animation-delay:-1s" cx="64" cy="12" r="1.6"/><circle class="star" style="animation-delay:-2s" cx="88" cy="40" r="1.6"/></g>`;
const drops=(n,cls,col,y0)=>{let o='';for(let i=0;i<n;i++){const x=30+i*(40/(n-1||1));o+=`<line class="${cls}" style="animation-delay:-${(i*0.37).toFixed(2)}s" x1="${x}" y1="${y0}" x2="${x-4}" y2="${y0+11}" stroke="${col}" stroke-width="4" stroke-linecap="round"/>`}return o};
const flakes=(n,y0)=>{let o='';for(let i=0;i<n;i++){const x=28+i*(44/(n-1||1));o+=`<circle class="flake" style="animation-delay:-${(i*0.7).toFixed(2)}s" cx="${x}" cy="${y0}" r="3.2" fill="#fff"/>`}return o};
const bolt=()=>`<polygon class="bolt" points="54,62 40,84 51,84 46,100 66,74 54,74 62,62" fill="#ffd23d" stroke="#ffb300" stroke-width="1.5" stroke-linejoin="round"/>`;
const fog=()=>[0,1,2].map(i=>`<rect class="bar" style="animation-delay:-${i*1.4}s" x="${16+i*4}" y="${62+i*11}" width="${64-i*6}" height="6" rx="3" fill="#dfe6f2" opacity="${.95-i*.2}"/>`).join('');

function build(idx){
  const night=idx>=100,b=idx%100,id=++uid;
  const body=(()=>{switch(b){
    case 1: return night?moon(id,50,50,1.25)+stars():sun(id,50,50,1.2);
    case 2: return (night?moon(id,40,40,.95):sun(id,38,40,.95))+cloud(id,34,30,.62,'cl','c1');
    case 3: return (night?moon(id,38,38,.95):sun(id,36,38,.95))+cloud(id,10,18,.85,'cl','c1');
    case 4: return cloud(id,-4,2,.78,'cd','c2')+cloud(id,14,18,.85,'cl','c1');
    case 5: return cloud(id,5,-6,.9,'cd','c1')+drops(4,'drop','#5fb4ff',66);
    case 6: case 10: case 13: return cloud(id,5,-6,.9,'cd','c1')+drops(2,'drop','#5fb4ff',66)+flakes(3,72);
    case 7: case 9: return cloud(id,5,-6,.9,'cl','c1')+flakes(5,68);
    case 8: return (night?moon(id,70,28,.55):sun(id,72,26,.55))+cloud(id,5,-2,.85,'cd','c1')+drops(3,'drop','#5fb4ff',68);
    case 11: case 12: return cloud(id,8,-8,.85,'cl','c1')+fog();
    case 14: return cloud(id,5,-10,.9,'cs','c1')+drops(2,'drop','#5fb4ff',66).replace(/x1="(\d+)"/,'x1="30"')+bolt();
    case 15: return cloud(id,5,-6,.9,'cd','c1')+drops(5,'drizzle','#9fd0ff',68);
    case 16: return fog().replace(/#dfe6f2/g,'#e0b878');
    default: return cloud(id,10,10,.85,'cl','c1');
  }})();
  return `<svg class="wx" viewBox="0 0 100 100" xmlns="http://www.w3.org/2000/svg">${defs(id)}${body}</svg>`;
}
function theme(idx,hasData){ // background gradient colors for the fullscreen page
  const night=idx>=100,b=idx%100;
  if(!hasData)return['#1d2b4a','#0b1224'];
  if(b===14)return night?['#2b2447','#0c0a1a']:['#3b3a5c','#14131f'];
  if([5,6,8,10,13,15].includes(b))return night?['#1b2840','#080d18']:['#3a4f6b','#141c28'];
  if([7,9].includes(b))return night?['#2a3a55','#0e1422']:['#7f93ad','#2b3a50'];
  if([11,12,16].includes(b))return['#4b5563','#1c222b'];
  if(b===4)return night?['#26324a','#0a0f1a']:['#52627c','#1d2635'];
  return night?['#16264a','#050a1a']:['#1e78d6','#0a2c63'];
}
window.WX={icon:(idx,px)=>{const d=document.createElement('div');d.innerHTML=build(idx);const s=d.firstChild;s.setAttribute('width',px);s.setAttribute('height',px);return d.innerHTML},theme,
  label:b=>({1:'Sunny',2:'Mostly clear',3:'Partly cloudy',4:'Cloudy',5:'Rain',6:'Rain & snow',7:'Snow',8:'Showers',9:'Snow showers',10:'Sleet',11:'Light fog',12:'Dense fog',13:'Freezing rain',14:'Thunderstorms',15:'Drizzle',16:'Dust storm'})[b%100]||'—'};
})();
