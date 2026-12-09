#version 450
layout(early_fragment_tests) in;
layout(location=0) out vec4 color;
layout(set=0,binding=2,std430) buffer Counters {uint samples[];} counters;
layout(push_constant) uniform Fix {
  vec4 position_fix;
  vec4 fragment_fix;
  layout(offset=32) uint counter_slot;
} fix;
void main() {
  if(!gl_HelperInvocation)atomicAdd(counters.samples[fix.counter_slot],1u);
  color=vec4(0.25,0.5,0.75,1.0);
}
