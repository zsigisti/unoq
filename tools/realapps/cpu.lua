local function tree(d) if d==0 then return {} end return {tree(d-1),tree(d-1)} end
local function chk(t) if t[1] then return 1+chk(t[1])+chk(t[2]) end return 1 end
local n=0; for i=1,24 do n=n+chk(tree(14)) end
local t={}; for i=1,200000 do t[i]=(i*7919)%1000003 end; table.sort(t)
local w={}; for i=1,200000 do local k="k"..(i%5000); w[k]=(w[k] or 0)+1 end
local s={}; for i=1,60000 do s[#s+1]=string.format("%05d:%s",i,("x"):rep(i%20)) end
s=table.concat(s,"\n"); local c=0; for a in s:gmatch("%d+") do c=c+#a end
local x=0.0; for i=1,6000000 do x=x+i%7*0.5 end
print(n,t[1],c,x)
