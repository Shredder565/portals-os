create table t(a,b);
insert into t values(1,"x"),(2,"y"),(3,"z");
select count(*),sum(a) from t;
select group_concat(b,"-") from t;
