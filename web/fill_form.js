// Shared by config_body.html and setup_body.html (included at build time).
// c is window.WB_CFG. With `partial`, saved values that have no field are skipped.
function fillForm(f,c,partial){
  Object.keys(c.v).forEach(function(k){
    var el=f.elements[k],v=String(c.v[k]);
    if(!el){if(partial)return;throw new Error('no field '+k)}
    if(el.tagName==='SELECT'){
      if(!v)return;
      // Keep a saved value that isn't in the list.
      if(!Array.prototype.some.call(el.options,function(o){return o.value===v}))
        el.add(new Option(v==='custom'?'Custom (keep current)':v+(k==='mains_v'?' V':'')+' \u2014 custom',v));
    }
    el.value=v;
  });
  Object.keys(c.saved).forEach(function(k){
    var on=c.saved[k],box=f.querySelector("[data-clear='"+k+"']");
    if(on)f.elements[k].placeholder='Saved. Leave blank to keep it';
    else if(box)box.remove();
  });
  f.elements.csrf.value=window.WB_CSRF;
}
function fillFailed(f,e){
  var p=document.createElement('p');p.style.color='var(--danger)';
  p.textContent='Could not load the saved settings ('+(e.message||e)+'). Reload the page before saving.';
  f.prepend(p);
}
