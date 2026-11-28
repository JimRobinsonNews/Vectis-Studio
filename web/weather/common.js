// Shared by the weather graphics: polling + on-air detection against the switcher state.
window.WXC={
  qs:new URLSearchParams(location.search),
  async weather(){try{return await (await fetch('/api/weather',{cache:'no-store'})).json()}catch(e){return null}},
  watch(isOn,cb){ // calls cb(on) whenever the on-air flag changes
    let last=null;
    const tick=async()=>{try{const s=await (await fetch('/api/state',{cache:'no-store'})).json();const on=isOn(s);if(on!==last){last=on;cb(on)}}catch(e){}setTimeout(tick,250)};
    tick();
  },
  unit:u=>u==='C'?'°C':'°F'
};
