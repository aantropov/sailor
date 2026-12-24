defines: []
glslCommon: |
  #version 460
  #extension GL_ARB_separate_shader_objects : enable

glslCompute: |  
  // The code below taken from the next source: https://bruop.github.io/exposure/
  layout(std430, set = 0, binding = 0) buffer DataSSBO
  {	
  	 uint data[];
  } histogram;  
  
  layout(set = 0, binding = 1, r32f) uniform image2D s_texColor;
  
  layout(push_constant) uniform Constants
  {
  	float minLog2Luminance;
    float log2LuminanceRange;
    float lowPercentile;
    float highPercentile;
    float minEV100;
    float maxEV100;
    float deltaTime;
    float speedUp;
    float speedDown;
    float resetHistory;
    float highlightProtectionEV;
    float padding2;
  } PushConstants;
  
  #define GROUP_SIZE 256
  
  // Shared histogram buffer used for storing intermediate sums for each work group
  shared uint histogramShared[GROUP_SIZE];
  
  layout(local_size_x = GROUP_SIZE, local_size_y = 1, local_size_z = 1) in; 
  void main() 
  {
    uint countForThisBin = histogram.data[gl_LocalInvocationIndex];
    histogramShared[gl_LocalInvocationIndex] = countForThisBin;
    
    barrier();
    
    // Reset the count stored in the buffer in anticipation of the next pass
    histogram.data[gl_LocalInvocationIndex] = 0;
    
    // A tiny number of black pixels or highlights such as the sun disk must not
    // steer exposure for the whole frame. Process the 256-bin histogram once
    // and average only the configured percentile interval.
    if (all(equal(gl_GlobalInvocationID.xy, uvec2(0))))
    {
        uint nonBlackCount = 0;
        for(uint index = 1; index < GROUP_SIZE; ++index)
        {
            nonBlackCount += histogramShared[index];
        }

        // EV100 = log2(8 * luminance) for ISO 100 reflected-light metering.
        // Clamping the target EV bounds how far a dark view may lift the night
        // sky and keeps physically authored daylight values inside the meter.
        const float minLuminance = exp2(PushConstants.minEV100) / 8.0f;
        const float maxLuminance = exp2(PushConstants.maxEV100) / 8.0f;
        float weightedAvgLum = minLuminance;
        if(nonBlackCount > 0)
        {
            const float lowRank = float(nonBlackCount) *
              clamp(PushConstants.lowPercentile, 0.0f, 1.0f);
            const float highRank = float(nonBlackCount) *
              clamp(PushConstants.highPercentile, 0.0f, 1.0f);
            // Meter the brightest tenth of the same trimmed range. Excluded
            // outliers such as the sun disc never enter either average.
            const float brightRank = mix(lowRank, highRank, 0.9f);
            float brightBins = 0.0f;
            float cumulative = 0.0f;
            float includedCount = 0.0f;
            float weightedBins = 0.0f;
            for(uint index = 1; index < GROUP_SIZE; ++index)
            {
                const float count = float(histogramShared[index]);
                const float nextCumulative = cumulative + count;
                const float included = max(
                  min(nextCumulative, highRank) - max(cumulative, lowRank),
                  0.0f);
                includedCount += included;
                weightedBins += included * float(index);
                brightBins += max(min(nextCumulative, highRank) - max(cumulative, brightRank), 0.0f) * float(index);
                cumulative = nextCumulative;
            }

            const float meanBin = weightedBins / max(includedCount, 1.0f);
            const float stopsPerBin = PushConstants.log2LuminanceRange / 254.0f;
            float logAverage = (meanBin - 1.0f) * stopsPerBin + PushConstants.minLog2Luminance;
            if (PushConstants.highlightProtectionEV > 0.0f)
            {
                // Allow normal contrast, then hold bright regions near two stops
                // above the meter. Fade out as the scene approaches night.
                const float brightBin = brightBins / max(highRank - brightRank, 1.0f);
                const float contrastEV = (brightBin - meanBin) * stopsPerBin;
                logAverage += smoothstep(-1.0f, 3.0f, logAverage) *
                    clamp(contrastEV - 1.9f, 0.0f, PushConstants.highlightProtectionEV);
            }
            weightedAvgLum = exp2(logAverage);
        }

        weightedAvgLum = clamp(
          weightedAvgLum,
          min(minLuminance, maxLuminance),
          max(minLuminance, maxLuminance));

        const float lumLastFrame = PushConstants.resetHistory < 0.5f
          ? imageLoad(s_texColor, ivec2(0, 0)).x : 0.0f;
        float adaptedLum = weightedAvgLum;
        if(lumLastFrame > 0.0f &&
           !isnan(lumLastFrame) && !isinf(lumLastFrame))
        {
            const float lastLogLuminance = log2(lumLastFrame);
            const float targetLogLuminance = log2(weightedAvgLum);
            const float meteredChange = targetLogLuminance - lastLogLuminance;
            const float adaptationSpeed = meteredChange > 0.0f
              ? PushConstants.speedUp
              : PushConstants.speedDown;
            // A window or the sun crossing the meter is not a camera cut.
            // Limit the target change in stops, retaining the actual elapsed time.
            const float elapsed = max(PushConstants.deltaTime, 0.0f) * adaptationSpeed;
            const float stepEV = meteredChange * (1.0f - exp2(-elapsed));
            adaptedLum = exp2(lastLogLuminance + clamp(stepEV, -2.1f * elapsed, 1.25f * elapsed));
        }
        imageStore(s_texColor, ivec2(0, 0), vec4(adaptedLum, 0.0, 0.0, 0.0));
    }
  } 
